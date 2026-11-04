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
export POMAR FLAGS RUN
pass=0; fail=0; skip=0
tmp=$(mktemp -d)
# progress: on a terminal one status line, rewritten in place; each part ends with a summary line
tty=0; [ -t 1 ] && tty=1
cur=""
clr() { if [ -n "$cur" ]; then printf '\r\033[K'; cur=""; fi; }
say() { clr; echo "$@"; }
prog() { [ $tty = 1 ] || return 0; cur=$1; printf '\r\033[K%s' "$1"; }
part=""; t0=$(date +%s)
# starts a part of the run; the previous one gets its summary line
begin() {
	done_part
	part=$1; part_p=$pass; part_f=$fail; part_t=$(date +%s); part_dt=""
	prog "$part ..."
}
done_part() {
	[ -n "$part" ] || return 0
	clr
	p=$((pass-part_p)); f=$((fail-part_f)); st=ok; [ $f = 0 ] || st=FAIL
	printf '%-4s %-38s %5d passed' $st "$part" $p
	[ $f = 0 ] || printf ', %d failed' $f
	printf '  %ds\n' ${part_dt:-$(($(date +%s)-part_t))}
	part=""
}
# the OS the programs are built for: the --target in FLAGS, else this machine's
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; MINGW*|MSYS*|CYGWIN*) tos=windows ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
jobs=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
# the long scripts run in three lanes beside everything else, one heavy thing per lane (a wine run
# takes GBs); bg leaves the output in $tmp/bg/NAME, the status in NAME.code, the seconds in NAME.time
mkdir "$tmp/bg"
bg() {
	n=$1; shift; s=$(date +%s)
	"$@" > "$tmp/bg/$n" 2>&1
	echo $? > "$tmp/bg/$n.code"
	echo $(($(date +%s)-s)) > "$tmp/bg/$n.time"
}
{ bg abi sh test/abi.sh; } &
lanes=$!
{ bg tui sh test/tui.sh; bg float sh test/float_fmt.sh 300000; } &
lanes="$lanes $!"
{ bg wasm sh test/wasm.sh; bg web sh test/web.sh; bg webgl sh test/webgl.sh; } &
lanes="$lanes $!"
# background jobs ignore Ctrl-C here: on an interrupt the lanes go down, children first
killtree() { for c in $(pgrep -P "$1"); do killtree "$c"; done; kill "$1" 2>/dev/null; }
trap 'for l in $lanes; do killtree $l; done; rm -rf "$tmp"; exit 130' INT TERM
# waits for a background script, then takes its seconds as the part's
await() {
	while [ ! -f "$tmp/bg/$1.time" ]; do sleep 0.2; done
	part_dt=$(cat "$tmp/bg/$1.time")
}
# a script's log: its lines but the last, then the last line, "N passed, M failed", into the counts
tally() {   # log, name
	clr; sed '$d' "$1" | grep -v '^$'
	r=$(tail -n 1 "$1"); rp=${r%% passed*}; rf=${r#*, }; rf=${rf%% failed*}
	case "$rp$rf" in *[!0-9]*|"") say "FAIL $2: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+rp)); fail=$((fail+rf)) ;; esac
}
# runs the "kind path" lines of $tmp/jobs through test/one.sh on all cores; one.sh ends each with "@@ status path"
pool() {
	n=$(wc -l < "$tmp/jobs")
	xargs -P "$jobs" -L 1 sh test/one.sh < "$tmp/jobs" 2>&1 | {
		p=0; f=0; s=0; i=0
		while IFS= read -r line; do
			case "$line" in
				"@@ pass "*) p=$((p+1)) ;; "@@ skip "*) s=$((s+1)) ;; "@@ fail "*) f=$((f+1)) ;;
				*) clr; echo "$line"; continue ;;
			esac
			i=$((i+1)); prog "$part [$i/$n] ${line#@@ * }"
		done
		echo "$p $f $s" > "$tmp/counts"
	}
	read p f s < "$tmp/counts"; pass=$((pass+p)); fail=$((fail+f)); skip=$((skip+s))
}
begin "test/ok: build, run, compare"
for f in test/ok/*.pmr; do echo "ok $f"; done > "$tmp/jobs"; pool
begin "test/err: compile errors"
for f in test/err/*.pmr; do echo "err $f"; done > "$tmp/jobs"; pool
# project directories (test/project, test/project_*): pomar build dir finds the one file with fn main
begin "test/project*: directory builds"
for d in test/project test/project_*; do [ -f "$d/expected.out" ] && echo "project $d"; done > "$tmp/jobs"; pool
# pomar test: _test files join their module, one process per test, a Go-style report. The time of a
# failure and the call chain lines are dropped, they vary.
begin "pomar test"
ptest() { $POMAR test "$@" $FLAGS 2>&1; echo "exit $?"; }
pfilter() { sed 's/  ([0-9.]*s)$//' | grep -v '^      at '; }
pcheck() {   # name, args, expected output (exit line included)
	name=$1; want=$2; shift 2
	if ptest "$@" | pfilter | cmp -s - "$want"; then pass=$((pass+1)); else say "FAIL pomar test: $name"; ptest "$@" | pfilter | diff "$want" - | head -20; fail=$((fail+1)); fi
}
d=test/project_test
# on Windows the lib's _windows_test file joins in, and its test fails on purpose
exp=$d/expected_test.out; [ -f "$d/expected_test.$tos.out" ] && exp="$d/expected_test.$tos.out"
{ cat $exp; echo "exit 1"; } > "$tmp/t_all.out"
pcheck "the project" "$tmp/t_all.out" $d
printf 'ok    test_blank\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_run.out"
pcheck "--run" "$tmp/t_run.out" $d --run test_blank
printf 'ok    test_verbose_output\n    hello from a passing test\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_v.out"
pcheck "-v" "$tmp/t_v.out" $d --run test_verbose -v
printf 'ok    test_twice\nok    test_shared_name\n2 passed, 0 failed\nexit 0\n' > "$tmp/t_main.out"
pcheck "the main module's tests, main not run" "$tmp/t_main.out" $d/main_test.pmr
printf 'ok    test_count\nok    test_blank\nok    test_shared_name\nok    test_verbose_output\nFAIL  test_assert_fails\n    before\n    %s/lib/words_test.pmr:20: panic: want 3 words\n      word_count("a b") = 2\nFAIL  test_panics\n    index 4\n    %s/lib/words_test.pmr:28: panic: index 4 out of range for length 3\nok    test_result_ok\nFAIL  test_result_err\n    %s/lib/words_test.pmr:35: panic: test returned an error\n5 passed, 3 failed\nexit 1\n' $d $d $d > "$tmp/t_file.out"
[ $tos = windows ] && printf 'ok    test_count\nok    test_blank\nok    test_shared_name\nok    test_verbose_output\nFAIL  test_assert_fails\n    before\n    %s/lib/words_test.pmr:20: panic: want 3 words\n      word_count("a b") = 2\nFAIL  test_panics\n    index 4\n    %s/lib/words_test.pmr:28: panic: index 4 out of range for length 3\nok    test_result_ok\nFAIL  test_result_err\n    %s/lib/words_test.pmr:35: panic: test returned an error\nFAIL  test_windows_only\n    %s/lib/words_windows_test.pmr:2: panic: ran the windows test file\n5 passed, 4 failed\nexit 1\n' $d $d $d $d > "$tmp/t_file.out"
pcheck "a file: its module only" "$tmp/t_file.out" $d/lib/words.pmr
# --timeout: the hung test fails with what it printed, the next still runs; 2s, as a fresh program starts slowly on macOS
dt=test/project_timeout
{ cat $dt/expected_test.out; echo "exit 1"; } > "$tmp/t_timeout.out"
pcheck "--timeout" "$tmp/t_timeout.out" $dt --timeout 2s
# normal builds ignore _test files and refuse them by name
if $POMAR build $d --quiet -o "$tmp/pt" 2> "$tmp/pt.err" && $RUN "$tmp/pt" | grep -qx "main ran: 3"; then pass=$((pass+1)); else say "FAIL a normal build of test/project_test"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
if $POMAR build $d/main_test.pmr --quiet -o "$tmp/pt" 2> "$tmp/pt.err"; then say "FAIL main_test.pmr built as a program"; fail=$((fail+1))
elif grep -qF "is a test file" "$tmp/pt.err"; then pass=$((pass+1)); else say "FAIL main_test.pmr: wrong error"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
# a test_ fn with the wrong signature is an error in a test build
$POMAR test test/err_test/bad_test.pmr --list 2> "$tmp/err.txt" >/dev/null && { say "FAIL test/err_test: compiled but should not"; fail=$((fail+1)); } || {
	ok=1
	grep -o '// error: .*' test/err_test/bad_test.pmr | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do grep -qF -- "$want" "$tmp/err.txt" || { say "FAIL test/err_test: missing error: $want"; ok=0; }; done < "$tmp/want.txt"
	if grep -q test_fine "$tmp/err.txt" || grep -q test_with_error "$tmp/err.txt"; then say "FAIL test/err_test: a good test was refused"; ok=0; fi
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
}
begin "test/stdin: big stdin, arguments"
# std/os reads all of a big stdin, past its first buffer, and sees the arguments
if $POMAR build test/stdin/big.pmr --quiet -o "$tmp/stdin" 2> "$tmp/stdin.err" &&
	awk 'BEGIN { for (i = 0; i < 200000; i++) printf "%c", 65 + (i % 26) }' | "$tmp/stdin" x y | grep -qx "200000 bytes, sum 15499928, args 2"; then pass=$((pass+1))
else say "FAIL test/stdin/big.pmr"; cat "$tmp/stdin.err"; fail=$((fail+1)); fi
# OS files: pomar check --os reads another OS's files; a file for another OS is not built by name
begin "test/project_os: per-OS files"
for os in linux macos windows wasm; do
	prog "$part --os $os"
	if $POMAR check test/project_os --os $os --quiet 2> "$tmp/os.err"; then pass=$((pass+1)); else say "FAIL test/project_os --os $os"; cat "$tmp/os.err"; fail=$((fail+1)); fi
done
other=windows; [ $tos = windows ] && other=linux
if $POMAR build test/project_os/tool_$other.pmr --quiet -o "$tmp/tool" 2> "$tmp/os.err"; then say "FAIL tool_$other.pmr built for $tos"; fail=$((fail+1))
elif grep -qF "is a file for $other" "$tmp/os.err"; then pass=$((pass+1)); else say "FAIL tool_$other.pmr: wrong error"; cat "$tmp/os.err"; fail=$((fail+1)); fi
begin "test/lint: builtin declarations"
# the declarations of the builtins in std all resolve
if POMAR_RESOLVE_DECLS=1 $POMAR check test/lint/decls.pmr --quiet 2> "$tmp/lint.err"; then pass=$((pass+1)); else say "FAIL std builtin declarations"; cat "$tmp/lint.err"; fail=$((fail+1)); fi
# a call of a builtin maps to its std declaration
POMAR_DECL_MAP=1 $POMAR check test/lint/decl_map.pmr --quiet 2>&1 | grep '^test[/\\]lint' | sed 's|[^ :]*[/\\]||g; s|\.pmr:[0-9]*$|.pmr|' > "$tmp/map.got"
if cmp -s "$tmp/map.got" test/lint/decl_map.expected; then pass=$((pass+1)); else say "FAIL builtin call to declaration map"; diff test/lint/decl_map.expected "$tmp/map.got" | head; fail=$((fail+1)); fi
# pomar api: a module's surface; and every pub name in std and vendor has a doc comment, for every OS
{ $POMAR api test/lint/api_sample.pmr; $POMAR api test/lint/api_sample first; $POMAR api test/lint/api_sample hidden 2>&1; } > "$tmp/api.got"
if cmp -s test/lint/api_sample.expected "$tmp/api.got"; then pass=$((pass+1)); else say "FAIL pomar api test/lint/api_sample"; diff test/lint/api_sample.expected "$tmp/api.got" | head; fail=$((fail+1)); fi
for os in linux macos windows wasm; do
	{ $POMAR api std --os $os; $POMAR api vendor --os $os; } > "$tmp/api.$os"
	awk '/^    \(no doc\)/ { print prev } /^[^ ].*: \(no doc\)$/ { print } { prev = $0 }' "$tmp/api.$os" | sort -u > "$tmp/nodoc.got"
	if [ -s "$tmp/nodoc.got" ]; then say "FAIL pomar api: std or vendor names with no doc comment for $os"; head -20 "$tmp/nodoc.got"; fail=$((fail+1)); else pass=$((pass+1)); fi
	# and a function that calls panic or assert says when, in a panics: line
	awk '/panics: undocumented/ { print prev } { prev = $0 }' "$tmp/api.$os" | sort -u > "$tmp/nopanics.got"
	if [ -s "$tmp/nopanics.got" ]; then say "FAIL pomar api: std or vendor functions that panic without a panics: line for $os"; head -20 "$tmp/nopanics.got"; fail=$((fail+1)); else pass=$((pass+1)); fi
done
# the guide is the part of the docs an agent keeps in its context: it has a line budget. Detail goes to
# doc/std.md, the spec, or the doc comments pomar api shows
guide_max=900
if [ "$(wc -l < doc/guide.md)" -le $guide_max ]; then pass=$((pass+1)); else say "FAIL doc/guide.md is over $guide_max lines ($(wc -l < doc/guide.md)): move detail to doc/std.md or the doc comments"; fail=$((fail+1)); fi
# pomar fmt: test/fmt/x.input formats to x.pmr, and every .pmr here formats (the result is checked
# against the input's tokens and comments) to a fixed point
begin "pomar fmt"
{
	for f in test/fmt/*.input; do echo "fmtin $f"; done
	for f in $(find std examples vendor test/ok test/fmt -name '*.pmr' | sort); do echo "fmt $f"; done
} > "$tmp/jobs"; pool
# the library starts over between runs: a second front end run in one process equals the first
begin "test/check_twice.sh: front end twice"
sh test/check_twice.sh > "$tmp/twice.out" 2>&1
tally "$tmp/twice.out" test/check_twice.sh
# pomar check --watch reruns on an edit, and on a new file an import asks for
begin "test/watch.sh: check --watch"
sh test/watch.sh > "$tmp/watch.out" 2>&1
tally "$tmp/watch.out" test/watch.sh
# the library on broken code: cut and damaged versions of every file load and check without a crash
begin "test/lib_fuzz.sh: broken code"
sh test/lib_fuzz.sh > "$tmp/fuzz.out" 2>&1
tally "$tmp/fuzz.out" test/lib_fuzz.sh
# release builds (wrapping, truncation)
begin "test/release.sh: release builds"
sh test/release.sh > "$tmp/release.out" 2>&1
tally "$tmp/release.out" test/release.sh
# the runtime's float printing against glibc: round trip, fewest digits, closest text
begin "test/float_fmt.sh: float printing"
await float
if [ "$(cat "$tmp/bg/float.code")" = 0 ] && grep -q '^ok: 0 failures' "$tmp/bg/float"; then pass=$((pass+1))
elif grep -q '^skipped' "$tmp/bg/float"; then skip=$((skip+1))
else say "FAIL test/float_fmt.sh"; tail -n 5 "$tmp/bg/float"; fail=$((fail+1)); fi
# wasm: a few programs again under node (skipped without `make wasm` and node)
begin "test/wasm.sh: wasm under node"
await wasm; tally "$tmp/bg/wasm" test/wasm.sh
# --target web: the event ring and preload under a node stand-in, and Firefox when there is one
begin "test/web.sh: --target web"
await web; tally "$tmp/bg/web" test/web.sh
# vendor/gl on a fake WebGL2 under node (skipped like wasm.sh)
begin "test/webgl.sh: vendor/gl"
await webgl; tally "$tmp/bg/webgl" test/webgl.sh
# the std/tui demos in a pty: keys in xterm and kitty encodings, resizes, quitting (skipped without python3)
begin "test/tui.sh: tui demos in a pty"
await tui; tally "$tmp/bg/tui" test/tui.sh
# the C ABI matrix: structs by value to C, in every native build mode
begin "test/abi.sh: C ABI matrix"
await abi; tally "$tmp/bg/abi" test/abi.sh
wait
done_part
rm -rf "$tmp"
[ $skip = 0 ] || echo "skipped $skip on $tos${RUN:+ under $RUN} (their .skip files)"
echo "$pass passed, $fail failed in $(($(date +%s)-t0))s"
[ $fail = 0 ]
