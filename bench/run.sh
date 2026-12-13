#!/bin/sh
# Compile-speed benchmark: builds a generated 50k-line program several times
# and compares the median compiler time with bench/baseline.txt.
#   bench/run.sh          check against the baseline; exits 1 if over 10% slower
#   bench/run.sh --save   record the current numbers as the new baseline
# "front" is parse + check + codegen on one thread: the compiler's own work,
# without the linker or thread scheduling noise. It is what the check compares.
# The baseline is per machine: save it on yours before comparing.
mode=${1:-check}
cd "$(dirname "$0")/.."
RUNS=${RUNS:-9}
POMAR=${POMAR:-./build/pomar}
LIMIT=${LIMIT:-10}   # percent slower than the baseline that still passes
make -s >/dev/null 2>&1 || { echo "build failed"; exit 1; }
out=build/bench
rm -rf "$out"; python3 bench/gen.py "$out/src" 50000
"$POMAR" build "$out/src/main.pmr" -o "$out/prog" --quiet || { echo "benchmark program does not compile"; exit 1; }

# one line of medians: front total parse check codegen
measure() {
	i=0
	while [ $i -lt "$RUNS" ]; do
		"$POMAR" build "$out/src/main.pmr" -o "$out/prog" --time "$@" 2>&1 >/dev/null | grep '^pomar:'
		i=$((i+1))
	done | awk -v runs="$RUNS" '
		# one line per phase: "pomar: check 17.9 ms"; the total line ends a run
		$3 == "ms" || $4 == "ms" { v = $3
		  if ($2 == "parse") p[n+1] = v; if ($2 == "check") c[n+1] = v; if ($2 == "codegen") g[n+1] = v
		  if ($2 == "total") { n++; t[n] = v; f[n] = p[n] + c[n] + g[n] } }
		function med(a, n,   i, j, x, s) { for (i = 1; i <= n; i++) s[i] = a[i]
			for (i = 2; i <= n; i++) { x = s[i]; for (j = i - 1; j >= 1 && s[j] > x; j--) s[j+1] = s[j]; s[j+1] = x }
			return s[int((n + 1) / 2)] }
		END { NR = n; if (NR != runs || NR == 0) { print "missing compiler timings" > "/dev/stderr"; exit 1 }
		      printf "%.1f %.1f %.1f %.1f %.1f\n", med(f, NR), med(t, NR), med(p, NR), med(c, NR), med(g, NR) }'
}
one=$(measure -j 1) || exit 1
all=$(measure) || exit 1
printf '%-22s %8s %8s %8s %8s %8s\n' "ms, median of $RUNS" front total parse check codegen
printf '%-22s %8s %8s %8s %8s %8s\n' "1 thread" $one
printf '%-22s %8s %8s %8s %8s %8s\n' "all threads" $all
front=${one%% *}

if [ "$mode" = "--save" ]; then
	echo "$front" > bench/baseline.txt
	echo "saved baseline: front $front ms"
	exit 0
fi
[ -f bench/baseline.txt ] || { echo "no baseline yet: run bench/run.sh --save"; exit 1; }
base=$(cat bench/baseline.txt)
awk -v f="$front" -v b="$base" -v l="$LIMIT" 'BEGIN {
	d = (f - b) * 100 / b
	printf "front %.1f ms against baseline %.1f ms: %+.1f%%\n", f, b, d
	if (d > l) { printf "SLOWER than the %d%% limit\n", l; exit 1 }
}'
