#!/bin/sh
# pomar check --watch: a broken file gives an error run, fixing it gives an ok run, a new import is watched.
cd "$(dirname "$0")/.."
POMAR="${POMAR:-$PWD/build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
tmp=$(mktemp -d)
printf 'fn main() {\n    let x: int = "no"\n}\n' > "$tmp/main.pmr"
$POMAR check "$tmp" --watch 2> "$tmp/log" &
pid=$!
sleep 0.5
printf 'import "lib"\nfn main() {\n    lib::f()\n}\n' > "$tmp/main.pmr"
sleep 0.6
printf 'pub fn f() {}\n' > "$tmp/lib.pmr"
sleep 0.6
printf 'pub fn f() { let y: int = "no" }\n' > "$tmp/lib.pmr"
sleep 0.6
kill $pid; wait $pid 2>/dev/null
st=$(grep '^pomar: .* · ' "$tmp/log" | sed 's/ ·.*//' | tr '\n' ',')
if [ "$st" = "pomar: 1 error,pomar: failed,pomar: ok,pomar: 1 error," ]; then echo "1 passed, 0 failed"; rm -rf "$tmp"; exit 0; fi
echo "FAIL test/watch.sh: the runs were $st"; sed 's/^/    /' "$tmp/log"; echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
