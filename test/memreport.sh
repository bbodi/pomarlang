#!/bin/sh
# Exercise exit-time selection by running the same native binary with different environments.
set -eu
cd "$(dirname "$0")/.."
pomar=${POMAR:-./build/pomar}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
unset POMAR_MEMREPORT
cat > "$tmp/main.pmr" <<'PMR'
import "std/heap"
import "std/os"

#alloc fn main() {
    let mut arena  = #alloc mem::Arena.create(1000, name = "boundary")
    let mut memory = mut arena.allocator()
    let args = os::args()
    let size = if args.contains("tight") then 800 else 799
    let _ = mem::alloc_bytes(&mut memory, size)
    mem::free_everything(&mut memory)
    let mut store   = #alloc heap::Heap.create(4096, name = "store")
    let mut objects = mut store.allocator()
    if args.contains("holes") {
        // Three 128-byte blocks, then a larger block that cannot fit in the freed first one.
        let mut first = mem::alloc_bytes(&mut objects, 48)
        let _ = mem::alloc_bytes(&mut objects, 48)
        let _ = mem::alloc_bytes(&mut objects, 48)
        mem::free_bytes(&mut objects, mut first)
        let _ = mem::alloc_bytes(&mut objects, if args.contains("below") then 192 else 176)
    } else {
        let _ = mem::alloc_bytes(&mut objects, 16)
    }
    mut store.free_all()
    let idle = #alloc mem::Arena.create(65536, commit_now = true, name = "idle")
    os::exit(0)
}
PMR
build() { "$pomar" build "$tmp/main.pmr" --quiet -o "$tmp/report" "$@"; }
run() { "$tmp/report" "$@" >"$tmp/out" 2>"$tmp/err"; }
# env, not VAR=x run: bash as /bin/sh (macOS) keeps an assignment before a function call after it returns
run_env() { mode=$1; shift; env POMAR_MEMREPORT="$mode" "$tmp/report" "$@" >"$tmp/out" 2>"$tmp/err"; }
fail() { echo "FAIL memreport: $1"; cat "$tmp/err"; exit 1; }
quiet() { test ! -s "$tmp/err" || fail "expected empty stderr"; }
has() { grep -Eq "$1" "$tmp/err" || fail "missing $1"; }
lacks() { if grep -Eq "$1" "$tmp/err"; then fail "unexpected $1"; fi; }

build
run
quiet
run tight
has '^  boundary .*80%.*near cap, suggested >= 1 KB'
lacks '^  (store|idle) '
run holes below
quiet
run holes
has '^  store .*reach 640 B .*25% over peak from holes'
lacks '^  boundary |suggested'
run_env 1
has '^  store .*0 B +1 +1$'
has '1 range without allocations.*POMAR_MEMREPORT=all'
lacks '^  idle |suggested'
run_env all
has '^  idle .*0%.*no allocations this run'
# Page rounding varies by platform. Pre-touching 65536 bytes must cover at least 64 KB.
case $(uname -s) in Linux|Darwin)
    awk '$1 == "idle" { ok = $8 >= 64 && $9 == "KB" } END { exit !ok }' "$tmp/err" || fail "missing pre-touched pages"
esac
run_env 0 tight
quiet
build --flag no_memreport
run tight
quiet
run_env 1
has '^  store '
build --flag memreport
run
has '^  boundary '
run_env 0
quiet
build --release
run_env all tight
quiet

"$pomar" build test/ok/memory_soft_cap.pmr --quiet -o "$tmp/report"
run
has '^  frame .*over its cap from .*where --release fails, suggested >='
has '^  documents .*reach .*over peak from holes'
lacks '^  (table|idle) '
run_env 0
has 'warning: frame went past its cap'
lacks 'memory at exit'
