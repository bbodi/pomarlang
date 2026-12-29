#!/bin/sh
# pomar test --slowest and --failed: the times after the summary, and the failures one run leaves for the next.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
pass=0; fail=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export XDG_CACHE_HOME="$tmp/cache" LOCALAPPDATA="$tmp/cache"   # the failures recorded here are not the user's
cache="$tmp/cache/pomar/failed-tests"
ok() { pass=$((pass+1)); }
bad() { echo "FAIL test/test_flags.sh: $1"; sed 's/^/    /' "$tmp/log" | cut -c 1-300 | head -20; fail=$((fail+1)); }
code() {   # code WANT LABEL args...: the exit code of pomar
	want=$1 label=$2; shift 2
	"$POMAR" "$@" > "$tmp/log" 2>&1; got=$?
	if [ $got = "$want" ]; then ok; else bad "$label: exit code $got, want $want"; fi
}
said() { if grep -Fq -- "$1" "$tmp/log"; then ok; else bad "no line with: $1"; fi; }
ran() { got=$(sed -n 's/^run   //p' "$tmp/log" | tr '\n' ' '); if [ "$got" = "$1" ]; then ok; else bad "ran [$got], want [$1]"; fi; }
recorded() { got=$(cat "$cache"/* 2> /dev/null | grep -c '\.test_'); if [ "$got" = "$1" ]; then ok; else bad "$got failures recorded, want $1"; fi; }

app="$tmp/app"; mkdir "$app" "$tmp/other"
printf 'pub fn one() -> int { return 1 }\n' > "$app/calc.pmr"
tests() {   # tests A B: what test_a and test_b expect
	cat > "$app/calc_test.pmr" <<EOF2
import "std/os"
fn test_a() { assert(one() == $1) }
fn test_b() { assert(one() == $2) }
fn test_slow() { os::sleep(0.06) }
fn test_mid() { os::sleep(0.025) }
EOF2
}
tests 1 1
printf 'pub fn two() -> int { return 2 }\n' > "$tmp/other/twice.pmr"
printf 'fn test_two() { assert(two() == 2) }\n' > "$tmp/other/twice_test.pmr"

# --slowest: after the summary, slowest first, no more than ran
order() { sed -n '/^slowest:$/,$p' "$tmp/log" | sed -n 's/^  *[0-9][0-9]*\.[0-9] ms  //p' | tr '\n' ' '; }
code 0 "--slowest 3" test "$app" --slowest 3
case "$(order)" in "calc.test_slow calc.test_mid calc.test_"[ab]" ") ok ;; *) bad "the three slowest: $(order)" ;; esac
if [ "$(sed -n '/passed/,$p' "$tmp/log" | head -2 | tr '\n' ' ')" = "4 passed, 0 failed slowest: " ]; then ok; else bad "slowest after the summary"; fi
code 0 "--slowest 99" test "$app" --slowest 99
if [ "$(order | wc -w)" -eq 4 ]; then ok; else bad "--slowest past the number of tests"; fi
code 0 "--slowest over several paths" test "$tmp/other" "$app" --slowest 2
if [ "$(order)" = "calc.test_slow calc.test_mid " ] && [ "$(grep -c '^slowest:' "$tmp/log")" = 1 ]; then ok; else bad "one list for several paths"; fi
said "5 passed, 0 failed"
for count in 0 -1 abc 3x 1.5 ""; do code 2 "--slowest '$count'" test "$app" --slowest "$count"; done
code 2 "--slowest with no number" test "$app" --slowest
for cmd in build run check; do
	code 2 "--slowest on pomar $cmd" "$cmd" "$app/calc.pmr" --slowest 3
	code 2 "--failed on pomar $cmd" "$cmd" "$app/calc.pmr" --failed
done

# --failed: recorded, run alone, kept while it fails, gone once it passes
code 0 "--failed before any failure" test "$app" --failed
said "no failed tests recorded for $app"
code 1 "--failed -o with nothing to build" test "$app" --failed -o "$tmp/bin"
said "so -o $tmp/bin is not written"
if [ -e "$tmp/bin" ]; then bad "a program built with no failed test"; else ok; fi
tests 1 5
code 1 "a run with a failure" test "$app"
recorded 1
if [ "$(ls -A "$app" | tr '\n' ' ')" = "calc.pmr calc_test.pmr " ]; then ok; else ls -A "$app" > "$tmp/log"; bad "a file left in the project"; fi
code 1 "--failed, still failing" test "$app" --failed --slowest 5 -v --timeout 5s
ran "test_b "
if [ "$(order)" = "calc.test_b " ]; then ok; else bad "--failed with --slowest"; fi
code 1 "--failed -o" test "$app" --failed -o "$tmp/bin"
if [ -x "$tmp/bin" ]; then ok; else bad "--failed -o builds the failed test"; fi
code 0 "--failed for another path" test "$tmp/other" --failed
said "no failed tests recorded"
(cd "$app" && "$POMAR" test --failed > "$tmp/log" 2>&1); ran "test_b "   # the same folder under another spelling
tests 1 1
code 0 "--failed once fixed" test "$app" --failed
ran "test_b "
recorded 0
code 0 "--failed after it passed" test "$app" --failed
said "no failed tests recorded"
ran ""

# a partial run settles only what it ran
tests 5 5
code 1 "two failures" test "$app"
recorded 2
tests 1 5
code 0 "--failed --run of the fixed one" test "$app" --failed --run test_a
ran "test_a "
recorded 1
code 0 "--failed --run of none" test "$app" --failed --run test_mid
said "that match --run test_mid"
code 1 "--run of a failing one" test "$app" --run test_b
recorded 1
code 1 "--failed over several paths" test "$tmp/other" "$app" --failed
ran "test_b "
said "0 passed, 1 failed"
tests 1 1
code 0 "a full run that passes" test "$app"
recorded 0

# a cache file that is not one, and an id that is no test any more
tests 1 5
code 1 "a failure to spoil" test "$app"
file=$(ls "$cache"/*)
head -1 "$file" > "$tmp/head"
{ cat "$tmp/head"; printf 'calc.test_gone\n'; } > "$file"
code 0 "a recorded test that is gone" test "$app" --failed
said "no failed tests recorded"
printf '\000\001garbage' > "$file"
code 0 "a cache file of garbage" test "$app" --failed
rm "$file"; mkdir "$file"
code 0 "a folder in the cache file's place" test "$app" --failed
code 1 "a run that cannot be recorded" test "$app"
said "3 passed, 1 failed"

echo "$pass passed, $fail failed"
[ $fail = 0 ]
