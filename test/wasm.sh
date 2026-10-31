#!/bin/sh
# Programs from test/ok that must also give the same output under --target wasm, run with node.
# Needs `make wasm` and node; skipped (exit 0, says so) when either is missing.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="./build/pomar"
if [ ! -f build/rt_wasm.o ] || ! command -v node >/dev/null 2>&1; then echo "skipped: no wasm runtime or node"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
for name in pool_api copy_deep_fixed_pool pool pool_own index_overload; do
	if ! $POMAR build "test/ok/$name.pmr" --target wasm --quiet -o "$tmp/$name.wasm" 2> "$tmp/$name.err"; then
		echo "FAIL test/ok/$name.pmr: does not compile for wasm"; sed 's/^/    /' "$tmp/$name.err" | head -10; fail=$((fail+1)); continue
	fi
	node --stack-size=7800 rt/wasm/host.mjs "$tmp/$name.wasm" > "$tmp/$name.got" 2>&1
	if cmp -s "test/ok/$name.out" "$tmp/$name.got"; then pass=$((pass+1)); else echo "FAIL test/ok/$name.pmr under wasm: output differs"; diff "test/ok/$name.out" "$tmp/$name.got" | head -10; fail=$((fail+1)); fi
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
