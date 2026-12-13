#!/bin/sh
# The C ABI matrix (test/ok/ffi_abi.pmr, ffi_abi_ptr.pmr: structs by value to and from C) in every
# way the compiler can build and link a program here: tinygen's machine code (debug), --release,
# --cc with each C compiler found, one object and multiple workers (including over 16 C files). The wasm run is in wasm.sh;
# linux arm64 under qemu and Windows x64 under wine are in abi/cross.sh, run at the end.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
pass=0; fail=0
tmp=$(mktemp -d)
# the cross half (wine, qemu) runs beside the native builds
[ -f build/tinygen.o ] && { sh test/abi/cross.sh > "$tmp/cross.out" 2>&1; } &
modes="debug|release:--release|cc_j24:--cc -j 24|j1:-j 1|j4:-j 4|release_j20:--release -j 20"
# with cl the runtime object is MSVC's: gcc and clang would not link with it
if ! command -v cl >/dev/null 2>&1; then
	command -v clang >/dev/null 2>&1 && modes="$modes|clang:--cc=clang|release_clang:--release --cc=clang"
	command -v gcc >/dev/null 2>&1 && modes="$modes|gcc:--cc=gcc"
fi
for name in ffi_abi ffi_abi_ptr; do
	oldifs=$IFS; IFS='|'
	for m in $modes; do
		IFS=$oldifs
		label=${m%%:*}; flags=""; case "$m" in *:*) flags=${m#*:} ;; esac
		if ! $POMAR build "test/ok/$name.pmr" --quiet $flags -o "$tmp/$name.$label" 2> "$tmp/err"; then
			echo "FAIL $name ($label): does not compile"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1)); IFS='|'; continue
		fi
		"$tmp/$name.$label" > "$tmp/got" 2>&1
		if cmp -s "test/ok/$name.out" "$tmp/got"; then pass=$((pass+1)); else echo "FAIL $name ($label): output differs"; diff "test/ok/$name.out" "$tmp/got" | head -10; fail=$((fail+1)); fi
		IFS='|'
	done
	IFS=$oldifs
done
# linux arm64 (qemu) and Windows x64 (wine), when this machine has the tools
wait
if [ -f build/tinygen.o ]; then
	sed '$d' "$tmp/cross.out"
	cr=$(tail -n 1 "$tmp/cross.out")
	cp=${cr%% passed*}; cf=${cr#*, }; cf=${cf%% failed*}
	case "$cp$cf" in *[!0-9]*|"") echo "FAIL test/abi/cross.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+cp)); fail=$((fail+cf)) ;; esac
fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
