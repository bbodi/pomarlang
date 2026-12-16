#!/bin/sh
# A code generation thread that does not start, or cannot be joined, fails the build:
# a message, a nonzero exit, no link of the objects or C files an earlier build left.
cd "$(dirname "$0")/.." || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
pomar=${POMAR:-./build/pomar}
case $(uname -s) in Linux) ;; *) echo "0 passed, 0 failed (LD_PRELOAD shim: Linux only)"; exit 0 ;; esac
${CC:-cc} -shared -fPIC -O1 test/thread_faults.c -o "$tmp/fault.so" -ldl || exit 1
pass=0
fail=0
# build spec opts...: spec is FAULT_CREATE=n, FAULT_JOIN=n or FAULT_NONE=1
build() {
	fault=$1; shift
	env $fault LD_PRELOAD="$tmp/fault.so" timeout 120 "$pomar" build test/ok/tui_status.pmr --quiet "$@" -o "$tmp/out" > "$tmp/log" 2>&1
}
works() {
	build FAULT_NONE=1 "$@" && "$tmp/out" > "$tmp/run.out" && diff -u test/ok/tui_status.out "$tmp/run.out"
}
# the files of a good build stay beside the output, so a failed build has stale ones to link
fails() {
	spec=$1 message=$2; shift 2
	works "$@" || { echo "a good build failed: $*"; cat "$tmp/log"; return 1; }
	rm -f "$tmp/out"
	build "$spec" "$@"
	code=$?
	if [ "$code" = 0 ] || [ "$code" -ge 124 ]; then echo "$spec $*: exit $code"; cat "$tmp/log"; return 1; fi
	[ ! -e "$tmp/out" ] || { echo "$spec $*: linked a program"; return 1; }
	grep -q "$message" "$tmp/log" || { echo "$spec $*: no '$message'"; cat "$tmp/log"; return 1; }
	! grep -qi 'link\|mold\|ld returned' "$tmp/log" || { echo "$spec $*: reached the link"; cat "$tmp/log"; return 1; }
}
# a good traced build writes its trace. A failed join exits while workers may still record zones: no trace
traced() {
	good="$tmp/good.json" bad="$tmp/bad.json"
	rm -f "$good" "$bad"
	works --time-trace "$good" "$@" || { echo "a good traced build failed: $*"; cat "$tmp/log"; return 1; }
	grep -q '"traceEvents"' "$good" || { echo "a good traced build wrote no trace: $*"; return 1; }
	rm -f "$tmp/out"
	build FAULT_JOIN=1 --time-trace "$bad" "$@"
	code=$?
	[ "$code" = 1 ] || { echo "traced FAULT_JOIN=1 $*: exit $code"; cat "$tmp/log"; return 1; }
	[ ! -e "$tmp/out" ] || { echo "traced FAULT_JOIN=1 $*: linked a program"; return 1; }
	grep -q "$wait" "$tmp/log" || { echo "traced FAULT_JOIN=1 $*: no '$wait'"; cat "$tmp/log"; return 1; }
	[ ! -e "$bad" ] || { echo "traced FAULT_JOIN=1 $*: wrote a trace"; return 1; }
}
check() { if "$@"; then pass=$((pass+1)); else fail=$((fail+1)); fi; }
start='could not start a code generation thread'
wait='could not wait for a code generation thread'
check works -j 4
check works --emit-c -j 2
check fails FAULT_CREATE=1 "$start" -j 4
check fails FAULT_CREATE=2 "$start" -j 4
check fails FAULT_CREATE=4 "$start" -j 4
check fails FAULT_CREATE=2 "$start" --emit-c -j 2
check fails FAULT_JOIN=1 "$wait" -j 4
check fails FAULT_JOIN=3 "$wait" -j 4
check fails FAULT_JOIN=2 "$wait" --emit-c -j 2
check traced -j 4
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
