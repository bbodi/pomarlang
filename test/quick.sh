#!/bin/sh
# The fast suite, a few seconds: every test/ok program, test/err file, test/project* directory
# and pomar fmt check, run in parallel on all cores, plus pomar test on test/project_test.
# Not run here (test/run.sh does): release builds, wasm, web, tui, the C ABI matrix, float
# printing, the library fuzz and check_twice. JOBS sets the parallelism. POMAR, FLAGS, RUN as in run.sh.
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR FLAGS RUN
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; MINGW*|MSYS*|CYGWIN*) tos=windows ;; *) tos=linux ;; esac ;;
esac
jobs=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
tmp=$(mktemp -d)
t0=$(date +%s)
tty=0; [ -t 1 ] && tty=1

# the job list: one "kind path" per line
{
	for f in test/ok/*.pmr; do echo "ok $f"; done
	for f in test/err/*.pmr; do echo "err $f"; done
	for d in test/project test/project_*; do [ -f "$d/expected.out" ] && echo "project $d"; done
	for f in test/fmt/*.input; do echo "fmtin $f"; done
	for f in $(find std examples vendor test/ok test/fmt -name '*.pmr' | sort); do echo "fmt $f"; done
} > "$tmp/jobs"
n=$(wc -l < "$tmp/jobs")

# one.sh prints a failure's lines and then "@@ status path"; count those, show the rest
xargs -P "$jobs" -L 1 sh test/one.sh < "$tmp/jobs" 2>&1 | {
	pass=0; fail=0; skip=0; i=0
	while IFS= read -r line; do
		case "$line" in
			"@@ pass "*) pass=$((pass+1)) ;;
			"@@ skip "*) skip=$((skip+1)) ;;
			"@@ fail "*) fail=$((fail+1)) ;;
			*) [ $tty = 1 ] && printf '\r\033[K'; echo "$line"; continue ;;
		esac
		i=$((i+1))
		[ $tty = 1 ] && printf '\r\033[K[%d/%d] %s' $i $n "${line#@@ * }"
	done
	[ $tty = 1 ] && printf '\r\033[K'
	echo "$pass $fail $skip" > "$tmp/counts"
}
read pass fail skip < "$tmp/counts"

# pomar test: the whole project, Go-style report; the time of a failure and call chains vary
d=test/project_test
# on Windows the lib's _windows_test file joins in, and its test fails on purpose
{ $POMAR test $d $FLAGS 2>&1; echo "exit $?"; } | sed 's/  ([0-9.]*s)$//' | grep -v '^      at ' > "$tmp/t.got"
exp=$d/expected_test.out; [ -f "$d/expected_test.$tos.out" ] && exp="$d/expected_test.$tos.out"
{ cat $exp; echo "exit 1"; } > "$tmp/t.want"
if cmp -s "$tmp/t.want" "$tmp/t.got"; then pass=$((pass+1)); else echo "FAIL pomar test $d"; diff "$tmp/t.want" "$tmp/t.got" | head -20; fail=$((fail+1)); fi

# several paths: each built and run on its own, one summary; a path that does not build is counted
{ $POMAR test $d/lib $d/missing $d/main.pmr $FLAGS 2>&1; echo "exit $?"; } | sed 's/  ([0-9.]*s)$//' | grep -v '^      at ' > "$tmp/t.got"
exp=$d/expected_multi.out; [ -f "$d/expected_multi.$tos.out" ] && exp="$d/expected_multi.$tos.out"
{ cat $exp; echo "exit 1"; } > "$tmp/t.want"
if cmp -s "$tmp/t.want" "$tmp/t.got"; then pass=$((pass+1)); else echo "FAIL pomar test with several paths"; diff "$tmp/t.want" "$tmp/t.got" | head -20; fail=$((fail+1)); fi

# pomar api: a module's surface, one name's whole doc
{ $POMAR api test/lint/api_sample.pmr; $POMAR api test/lint/api_sample first; $POMAR api test/lint/api_sample hidden 2>&1; } > "$tmp/api.got"
if cmp -s test/lint/api_sample.expected "$tmp/api.got"; then pass=$((pass+1)); else echo "FAIL pomar api test/lint/api_sample"; diff test/lint/api_sample.expected "$tmp/api.got" | head -20; fail=$((fail+1)); fi

rm -rf "$tmp"
[ $skip = 0 ] || echo "skipped $skip (their .skip files)"
echo "$pass passed, $fail failed in $(($(date +%s)-t0))s"
[ $fail = 0 ]
