#!/bin/sh
# --memtrace: sample.pmr runs with the recorder on and check.pmr reads the log it left; the output is
# compared with expected.out. ends.pmr checks the END record after a return, an exit, a panic and a stack overflow, and
# that a build without --memtrace leaves no log. Ends with "N passed, M failed" for test/run.sh.
cd "$(dirname "$0")/../.."
POMAR="${POMAR:-./build/pomar}"
tmp=$(mktemp -d)
pass=0; fail=0
ok() { pass=$((pass+1)); }
bad() { echo "FAIL test/memtrace: $1"; fail=$((fail+1)); }
if ! $POMAR build test/memtrace/sample.pmr --memtrace --quiet -o "$tmp/sample" 2> "$tmp/err" ||
   ! $POMAR build test/memtrace/check.pmr --quiet -o "$tmp/check" 2>> "$tmp/err" ||
   ! $POMAR build test/memtrace/ends.pmr --memtrace --quiet -o "$tmp/ends" 2>> "$tmp/err"; then
	bad "build"; cat "$tmp/err"
else
	POMAR_MEMTRACE="$tmp/sample.log" "$tmp/sample" > /dev/null
	"$tmp/check" "$tmp/sample.log" > "$tmp/got" 2>&1
	if cmp -s "$tmp/got" test/memtrace/expected.out; then ok; else bad "sample"; diff test/memtrace/expected.out "$tmp/got" | head -20; fi
	# a run without POMAR_MEMTRACE writes <program name>.memtrace in the working directory
	(cd "$tmp" && ./sample > /dev/null)
	if [ -s "$tmp/sample.memtrace" ]; then ok; else bad "default log name"; fi
	for how in return:0 exit:1 panic:2 overflow:2; do
		name=${how%%:*}; want=${how##*:}
		POMAR_MEMTRACE="$tmp/$name.log" "$tmp/ends" $name > "$tmp/$name.out" 2>&1
		# the handler ends the program itself: it does not crash on its own stack
		[ $name = overflow ] && { grep -q "panic: stack overflow in deeper" "$tmp/$name.out" && ok || bad "overflow: $(head -3 "$tmp/$name.out")"; }
		got=$("$tmp/check" "$tmp/$name.log" 2>&1 | grep '^end:')
		if [ "$got" = "end: $want (1 record)" ]; then ok; else bad "ends $name: $got"; fi
		# the exit scan: once, saying how the program ended; a panic scans no stack
		stack=1; [ $want = 2 ] && stack=0
		got=$("$tmp/check" "$tmp/$name.log" 2>&1 | grep '^scan:')
		if [ "$got" = "scan: $want stack $stack (1 record)" ]; then ok; else bad "scan after $name: $got"; fi
	done
fi
# without the flag nothing is recorded
if $POMAR build test/memtrace/ends.pmr --quiet -o "$tmp/plain" 2> "$tmp/err"; then
	(cd "$tmp" && rm -f plain.memtrace && ./plain return > /dev/null && [ ! -e plain.memtrace ]) && ok || bad "a build without --memtrace wrote a log"
else bad "plain build"; cat "$tmp/err"; fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
