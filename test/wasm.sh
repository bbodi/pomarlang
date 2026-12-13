#!/bin/sh
# Programs from test/ok that must also give the same output under --target wasm, run with node.
# Skipped (exit 0, says which tool is missing) without clang and wasm-ld, or zig, or without node.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="./build/pomar"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
if ! why=$(sh test/wasm_cc.sh); then echo "skipped: $why"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
for name in round5_values build_consts log log_file time_wall embed rand math array_helpers map_helpers utf8 unicode regex json static_tables thread_basic thread_atomic clone_deep_fixed index_overload ffi_structs ffi_abi ffi_fn_pointers web_run memory_v2_usage memory_v2_heap memory_v2_text os os_io os_meta os_dirs os_file path read_empty_file parse_numbers fixed_wide map_churn thread_many; do
	if ! $POMAR build "test/ok/$name.pmr" --target wasm --quiet -o "$tmp/$name.wasm" 2> "$tmp/$name.err"; then
		echo "FAIL test/ok/$name.pmr: does not compile for wasm"; sed 's/^/    /' "$tmp/$name.err" | head -10; fail=$((fail+1)); continue
	fi
	node --stack-size=7800 rt/wasm/host.mjs "$tmp/$name.wasm" > "$tmp/$name.got" 2>&1
	if cmp -s "test/ok/$name.out" "$tmp/$name.got"; then pass=$((pass+1)); else echo "FAIL test/ok/$name.pmr under wasm: output differs"; diff "test/ok/$name.out" "$tmp/$name.got" | head -10; fail=$((fail+1)); fi
done
# A host can call an export before pmr_start, including in a debug build with the shadow stack.
cat > "$tmp/export.pmr" <<'EOF'
#export fn twice(x: i32) -> i32 { return x * 2 }
#export fn greet() { println("hello") }
#export("inc") fn plus_one(x: int) -> int { return x + 1 }
fn main() {}
EOF
if $POMAR build "$tmp/export.pmr" --target wasm --quiet -o "$tmp/exp.wasm" && node - "$tmp/exp.wasm" <<'EOF'
const assert = require("node:assert/strict");
const mod = new WebAssembly.Module(require("node:fs").readFileSync(process.argv[2]));
const env = Object.fromEntries(WebAssembly.Module.imports(mod).map(({name}) => [name, () => 0]));
let output = "";
env.host_write = (fd, ptr, len) => {
	assert.equal(fd, 1n);
	output += Buffer.from(memory.buffer, ptr, Number(len)).toString();
};
const {twice, inc, greet, memory, pmr_start} = new WebAssembly.Instance(mod, {env}).exports;
assert.equal(twice(21), 42);
greet();
assert.equal(output, "hello\n");
pmr_start();
assert.equal(inc(41n), 42n);
EOF
then pass=$((pass+1)); else echo "FAIL wasm #export"; fail=$((fail+1)); fi
# a module's _wasm file, not the host OS's
if $POMAR build test/project_os --target wasm --quiet -o "$tmp/os.wasm" 2> "$tmp/os.err" && node rt/wasm/host.mjs "$tmp/os.wasm" > "$tmp/os.got" 2>&1 && printf '[wasm] [host]\n40\n' | cmp -s - "$tmp/os.got"; then pass=$((pass+1))
else echo "FAIL test/project_os under wasm"; cat "$tmp/os.err" "$tmp/os.got" 2>/dev/null | head -10; fail=$((fail+1)); fi
# pomar test under node: one process per test, the same report as native
{ cat test/project_test/expected_test.out; echo "exit 1"; } > "$tmp/t_all.out"
{ $POMAR test test/project_test --target wasm 2>&1; echo "exit $?"; } | sed 's/  ([0-9.]*s)$//' | grep -v -e '^      at ' -e '^run   ' > "$tmp/t_got.out"
if cmp -s "$tmp/t_all.out" "$tmp/t_got.out"; then pass=$((pass+1)); else echo "FAIL pomar test --target wasm"; diff "$tmp/t_all.out" "$tmp/t_got.out" | head -10; fail=$((fail+1)); fi
# a struct by value to a host import, or holding a pointer, is refused under wasm
for f in test/wasm_err/*.pmr; do
	if $POMAR build "$f" --target wasm --quiet -o "$tmp/err.wasm" 2> "$tmp/err.txt"; then echo "FAIL $f: compiled but should not"; fail=$((fail+1)); continue; fi
	ok=1
	grep -o '// error: .*' "$f" | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do
		grep -qF -- "$want" "$tmp/err.txt" || { echo "FAIL $f: missing error: $want"; ok=0; }
	done < "$tmp/want.txt"
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
# the pointer-holding structs of the ABI matrix are refused as a whole under wasm
if $POMAR build test/ok/ffi_abi_ptr.pmr --target wasm --quiet -o "$tmp/err.wasm" 2> "$tmp/err.txt"; then echo "FAIL test/ok/ffi_abi_ptr.pmr: compiled for wasm"; fail=$((fail+1));
elif grep -qF "holds a pointer" "$tmp/err.txt"; then pass=$((pass+1)); else echo "FAIL test/ok/ffi_abi_ptr.pmr: wrong wasm error"; fail=$((fail+1)); fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
