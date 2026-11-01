#!/bin/sh
# Runs every test: test/ok/*.pmr must compile, run, and print their .out file;
# test/err/*.pmr must fail to compile with every "// error: text" they list.
# If test/ok/<name>.aborts exists, the program must exit nonzero, its stdout must
# match <name>.out, and every nonblank line of <name>.stderr must be in its stderr.
# FLAGS adds build flags, RUN runs the programs: FLAGS="--target windows-x64" RUN=wine test/run.sh
# <name>.<os>.out replaces <name>.out on that OS. <name>.skip lists, one per line, the OSes
# and runners (wine) the test does not run on.
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
pass=0; fail=0; skip=0
tmp=$(mktemp -d)
# the OS the programs are built for: the --target in FLAGS, else this machine's
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
for f in test/ok/*.pmr; do
	name=$(basename "$f" .pmr)
	if [ -f "test/ok/$name.skip" ] && grep -qxE "$skips" "test/ok/$name.skip"; then skip=$((skip+1)); continue; fi
	exp="test/ok/$name.out"
	[ -f "test/ok/$name.$tos.out" ] && exp="test/ok/$name.$tos.out"
	if ! $POMAR build "$f" --quiet $FLAGS -o "$tmp/$name" 2> "$tmp/$name.err"; then
		echo "FAIL $f: does not compile"; sed 's/^/    /' "$tmp/$name.err" | head -20; fail=$((fail+1)); continue
	fi
	if [ -f "test/ok/$name.aborts" ]; then
		$RUN "$tmp/$name" > "$tmp/$name.got" 2> "$tmp/$name.stderr"
		code=$?
		if [ $code = 0 ]; then echo "FAIL $f: should abort but exited 0"; fail=$((fail+1)); continue; fi
		if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/$name.got"; then
			echo "FAIL $f: stdout differs"; diff "$exp" "$tmp/$name.got" | head -20; fail=$((fail+1)); continue
		fi
		bad=0
		if [ -f "test/ok/$name.stderr" ]; then
			while IFS= read -r want; do
				case "$want" in *[![:space:]]*) ;; *) continue ;; esac
				if ! grep -qF -- "$want" "$tmp/$name.stderr"; then
					echo "FAIL $f: stderr lacks: $want"; sed 's/^/    /' "$tmp/$name.stderr" | head -5; bad=1
				fi
			done < "test/ok/$name.stderr"
		fi
		if [ $bad = 1 ]; then fail=$((fail+1)); continue; fi
		pass=$((pass+1))
		continue
	fi
	$RUN "$tmp/$name" > "$tmp/$name.got" 2>&1
	if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/$name.got"; then
		echo "FAIL $f: output differs"; diff "$exp" "$tmp/$name.got" | head -20; fail=$((fail+1)); continue
	fi
	pass=$((pass+1))
done
for f in test/err/*.pmr; do
	if $POMAR check "$f" --quiet 2> "$tmp/err.txt"; then echo "FAIL $f: compiled but should not"; fail=$((fail+1)); continue; fi
	ok=1
	grep -o '// error: .*' "$f" | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do
		if ! grep -qF -- "$want" "$tmp/err.txt"; then echo "FAIL $f: missing error: $want"; sed 's/^/    /' "$tmp/err.txt" | head -10; ok=0; fi
	done < "$tmp/want.txt"
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
# project directories (test/project, test/project_*): pomar build dir finds the one file with fn main
for dir in test/project test/project_*; do
	[ -f "$dir/expected.out" ] || continue
	exp="$dir/expected.out"
	[ -f "$dir/expected.$tos.out" ] && exp="$dir/expected.$tos.out"
	if $POMAR build "$dir" --quiet $FLAGS -o "$tmp/project" 2> "$tmp/project.err" && $RUN "$tmp/project" | cmp -s - "$exp"; then
		pass=$((pass+1))
	else
		echo "FAIL $dir"; cat "$tmp/project.err"; fail=$((fail+1))
	fi
done
# pomar test: _test files join their module, one process per test, a Go-style report. The time of a
# failure and the call chain lines are dropped, they vary.
ptest() { $POMAR test "$@" $FLAGS 2>&1; echo "exit $?"; }
pfilter() { sed 's/  ([0-9.]*s)$//' | grep -v '^      at '; }
pcheck() {   # name, args, expected output (exit line included)
	name=$1; want=$2; shift 2
	if ptest "$@" | pfilter | cmp -s - "$want"; then pass=$((pass+1)); else echo "FAIL pomar test: $name"; ptest "$@" | pfilter | diff "$want" - | head -20; fail=$((fail+1)); fi
}
d=test/project_test
{ cat $d/expected_test.out; echo "exit 1"; } > "$tmp/t_all.out"
pcheck "the project" "$tmp/t_all.out" $d
printf 'ok    test_blank\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_run.out"
pcheck "--run" "$tmp/t_run.out" $d --run test_blank
printf 'ok    test_verbose_output\n    hello from a passing test\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_v.out"
pcheck "-v" "$tmp/t_v.out" $d --run test_verbose -v
printf 'ok    test_twice\nok    test_shared_name\n2 passed, 0 failed\nexit 0\n' > "$tmp/t_main.out"
pcheck "the main module's tests, main not run" "$tmp/t_main.out" $d/main_test.pmr
printf 'ok    test_count\nok    test_blank\nok    test_shared_name\nok    test_verbose_output\nFAIL  test_assert_fails\n    before\n    %s/lib/words_test.pmr:20: panic: want 3 words\n      count("a b") = 2\nFAIL  test_panics\n    index 4\n    %s/lib/words_test.pmr:28: panic: index 4 out of range for length 3\nok    test_result_ok\nFAIL  test_result_err\n    %s/lib/words_test.pmr:35: panic: test returned an error\n5 passed, 3 failed\nexit 1\n' $d $d $d > "$tmp/t_file.out"
pcheck "a file: its module only" "$tmp/t_file.out" $d/lib/words.pmr
# normal builds ignore _test files and refuse them by name
if $POMAR build $d --quiet -o "$tmp/pt" 2> "$tmp/pt.err" && $RUN "$tmp/pt" | grep -qx "main ran: 3"; then pass=$((pass+1)); else echo "FAIL a normal build of test/project_test"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
if $POMAR build $d/main_test.pmr --quiet -o "$tmp/pt" 2> "$tmp/pt.err"; then echo "FAIL main_test.pmr built as a program"; fail=$((fail+1))
elif grep -qF "is a test file" "$tmp/pt.err"; then pass=$((pass+1)); else echo "FAIL main_test.pmr: wrong error"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
# a test_ fn with the wrong signature is an error in a test build
$POMAR test test/err_test/bad_test.pmr --list 2> "$tmp/err.txt" >/dev/null && { echo "FAIL test/err_test: compiled but should not"; fail=$((fail+1)); } || {
	ok=1
	grep -o '// error: .*' test/err_test/bad_test.pmr | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do grep -qF -- "$want" "$tmp/err.txt" || { echo "FAIL test/err_test: missing error: $want"; ok=0; }; done < "$tmp/want.txt"
	if grep -q test_fine "$tmp/err.txt" || grep -q test_with_error "$tmp/err.txt"; then echo "FAIL test/err_test: a good test was refused"; ok=0; fi
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
}
# std/os reads all of a big stdin, past its first buffer, and sees the arguments
if $POMAR build test/stdin/big.pmr --quiet -o "$tmp/stdin" 2> "$tmp/stdin.err" &&
	awk 'BEGIN { for (i = 0; i < 200000; i++) printf "%c", 65 + (i % 26) }' | "$tmp/stdin" x y | grep -qx "200000 bytes, sum 15499928, args 2"; then pass=$((pass+1))
else echo "FAIL test/stdin/big.pmr"; cat "$tmp/stdin.err"; fail=$((fail+1)); fi
# OS files: pomar check --os reads another OS's files; a file for another OS is not built by name
for os in linux macos windows wasm; do
	if $POMAR check test/project_os --os $os --quiet 2> "$tmp/os.err"; then pass=$((pass+1)); else echo "FAIL test/project_os --os $os"; cat "$tmp/os.err"; fail=$((fail+1)); fi
done
if $POMAR build test/project_os/tool_windows.pmr --quiet -o "$tmp/tool" 2> "$tmp/os.err"; then echo "FAIL tool_windows.pmr built on this OS"; fail=$((fail+1))
elif grep -qF "is a file for windows" "$tmp/os.err"; then pass=$((pass+1)); else echo "FAIL tool_windows.pmr: wrong error"; cat "$tmp/os.err"; fail=$((fail+1)); fi
# the declarations of the builtins in std all resolve
if POMAR_RESOLVE_DECLS=1 $POMAR check test/lint/decls.pmr --quiet 2> "$tmp/lint.err"; then pass=$((pass+1)); else echo "FAIL std builtin declarations"; cat "$tmp/lint.err"; fail=$((fail+1)); fi
# a call of a builtin maps to its std declaration
POMAR_DECL_MAP=1 $POMAR check test/lint/decl_map.pmr --quiet 2>&1 | grep '^test/lint' | sed 's|[^ :]*/||g; s|\.pmr:[0-9]*$|.pmr|' > "$tmp/map.got"
if cmp -s "$tmp/map.got" test/lint/decl_map.expected; then pass=$((pass+1)); else echo "FAIL builtin call to declaration map"; diff test/lint/decl_map.expected "$tmp/map.got" | head; fail=$((fail+1)); fi
# pomar fmt: test/fmt/x.input formats to x.pmr, and every .pmr here formats (the result is checked
# against the input's tokens and comments) to a fixed point
for f in test/fmt/*.input; do
	if $POMAR fmt --stdin < "$f" 2> "$tmp/fmt.err" | cmp -s - "${f%.input}.pmr"; then pass=$((pass+1))
	else echo "FAIL pomar fmt $f"; cat "$tmp/fmt.err"; $POMAR fmt --stdin < "$f" 2>/dev/null | diff "${f%.input}.pmr" - | head -20; fail=$((fail+1)); fi
done
bad=0
for f in $(find std examples vendor test/ok test/fmt -name '*.pmr' | sort); do
	if ! $POMAR fmt --stdin < "$f" > "$tmp/fmt1.pmr" 2> "$tmp/fmt.err"; then echo "FAIL pomar fmt $f"; cat "$tmp/fmt.err"; bad=1
	elif ! $POMAR fmt --stdin < "$tmp/fmt1.pmr" | cmp -s - "$tmp/fmt1.pmr"; then echo "FAIL pomar fmt $f: a second run changes it"; bad=1; fi
done
if [ $bad = 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
# the library starts over between runs: a second front end run in one process equals the first
sh test/check_twice.sh > "$tmp/twice.out" 2>&1
sed '$d' "$tmp/twice.out"
tr=$(tail -n 1 "$tmp/twice.out")
tp=${tr%% passed*}
tf=${tr#*, }; tf=${tf%% failed*}
case "$tp$tf" in *[!0-9]*|"") echo "FAIL test/check_twice.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+tp)); fail=$((fail+tf)) ;; esac
# the library on broken code: cut and damaged versions of every file load and check without a crash
sh test/lib_fuzz.sh > "$tmp/fuzz.out" 2>&1
sed '$d' "$tmp/fuzz.out"
zr=$(tail -n 1 "$tmp/fuzz.out")
zp=${zr%% passed*}
zf=${zr#*, }; zf=${zf%% failed*}
case "$zp$zf" in *[!0-9]*|"") echo "FAIL test/lib_fuzz.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+zp)); fail=$((fail+zf)) ;; esac
# release builds (wrapping, truncation): test/release.sh prints its own "N passed, M failed" last
sh test/release.sh > "$tmp/release.out" 2>&1
sed '$d' "$tmp/release.out"
rel=$(tail -n 1 "$tmp/release.out")
rp=${rel%% passed*}
rf=${rel#*, }; rf=${rf%% failed*}
case "$rp$rf" in *[!0-9]*|"") echo "FAIL test/release.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+rp)); fail=$((fail+rf)) ;; esac
# the runtime's float printing against glibc: round trip, fewest digits, closest text
if sh test/float_fmt.sh 300000 > "$tmp/float.out" 2>&1 && grep -q '^ok: 0 failures' "$tmp/float.out"; then pass=$((pass+1))
else echo "FAIL test/float_fmt.sh"; tail -n 5 "$tmp/float.out"; fail=$((fail+1)); fi
# wasm: a few programs again under node (skipped without `make wasm` and node)
sh test/wasm.sh > "$tmp/wasm.out" 2>&1
sed '$d' "$tmp/wasm.out" | grep -v '^$'
wr=$(tail -n 1 "$tmp/wasm.out")
wp=${wr%% passed*}
wf=${wr#*, }; wf=${wf%% failed*}
case "$wp$wf" in *[!0-9]*|"") echo "FAIL test/wasm.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+wp)); fail=$((fail+wf)) ;; esac
# --target web: the event ring and preload under a node stand-in, and Firefox when there is one
sh test/web.sh > "$tmp/web.out" 2>&1
sed '$d' "$tmp/web.out" | grep -v '^$'
wr=$(tail -n 1 "$tmp/web.out")
wp=${wr%% passed*}
wf=${wr#*, }; wf=${wf%% failed*}
case "$wp$wf" in *[!0-9]*|"") echo "FAIL test/web.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+wp)); fail=$((fail+wf)) ;; esac
# vendor/gl on a fake WebGL2 under node (skipped like wasm.sh)
sh test/webgl.sh > "$tmp/webgl.out" 2>&1
sed '$d' "$tmp/webgl.out" | grep -v '^$'
gr=$(tail -n 1 "$tmp/webgl.out")
gp=${gr%% passed*}
gf=${gr#*, }; gf=${gf%% failed*}
case "$gp$gf" in *[!0-9]*|"") echo "FAIL test/webgl.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+gp)); fail=$((fail+gf)) ;; esac
# the std/tui demos in a pty: keys in xterm and kitty encodings, resizes, quitting (skipped without python3)
sh test/tui.sh > "$tmp/tui.out" 2>&1
sed '$d' "$tmp/tui.out" | grep -v '^$'
ur=$(tail -n 1 "$tmp/tui.out")
up=${ur%% passed*}
uf=${ur#*, }; uf=${uf%% failed*}
case "$up$uf" in *[!0-9]*|"") echo "FAIL test/tui.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+up)); fail=$((fail+uf)) ;; esac
# the C ABI matrix: structs by value to C, in every native build mode
sh test/abi.sh > "$tmp/abi.out" 2>&1
sed '$d' "$tmp/abi.out" | grep -v '^$'
ar=$(tail -n 1 "$tmp/abi.out")
ap=${ar%% passed*}
af=${ar#*, }; af=${af%% failed*}
case "$ap$af" in *[!0-9]*|"") echo "FAIL test/abi.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+ap)); fail=$((fail+af)) ;; esac
rm -rf "$tmp"
[ $skip = 0 ] || echo "skipped $skip on $tos${RUN:+ under $RUN} (their .skip files)"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
