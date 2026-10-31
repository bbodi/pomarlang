#!/bin/sh
# The ABI matrix on the platforms this machine is not. Windows x64: pomar --target windows-x64 under
# wine, in each build mode. Linux arm64 under qemu-aarch64: there is no aarch64 libc here, so a copy
# of the compiler whose code generator targets arm64 (one sed on gen.c) makes the program's objects,
# clang builds the C side, and they link with a small freestanding runtime (stub_a64.c: output and
# exit only).
# Each case is skipped, and says why, when a tool is missing. Last line: "N passed, M failed".
cd "$(dirname "$0")/../.."
here=$PWD
tmp=$(mktemp -d)
pass=0; fail=0
TINYGEN="${TINYGEN:-$HOME/dev/misc/tinygen}"
# the compiler copy: arch and os come from the environment
mkdir -p "$tmp/pomar/build"; cp -r src "$tmp/pomar/src"
if ! grep -q 'tyg_target tg = tyg_host_target();' src/gen.c; then echo "FAIL test/abi/cross.sh: gen.c no longer has the host target line to patch"; echo "0 passed, 1 failed"; exit 1; fi
sed -i 's|tyg_target tg = tyg_host_target();|tyg_target tg = tyg_host_target(); if (getenv("X_ARCH")) tg.arch = TYG_ARCH_ARM64;|' "$tmp/pomar/src/gen.c"
if ! cc -std=c99 -O1 -w -D_DEFAULT_SOURCE -I"$TINYGEN/include" "$tmp/pomar/src"/*.c build/tinygen.o -lpthread -o "$tmp/pomar/build/pomar" 2> "$tmp/cc.err"; then
	echo "FAIL test/abi/cross.sh: cannot build the cross compiler copy"; head -5 "$tmp/cc.err"; echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
fi
# build_objs <env assignment> <name>: the program's objects land beside -o, named <out>.N.o (the link step then fails, by design)
build_objs() { # $1 = X_ARCH=1, $2 = test name, $3 = output stem
	rm -f "$3".*.o
	env $1 POMAR_STD="$here/std" POMAR_VENDOR="$here/vendor" "$tmp/pomar/build/pomar" build "test/ok/$2.pmr" --quiet -j 3 -o "$3" > /dev/null 2>&1
	ls "$3".*.o > /dev/null 2>&1
}
want() { cmp -s "test/ok/$2.out" "$1" ; }
# ---- linux arm64 ----
if ! command -v qemu-aarch64 > /dev/null 2>&1; then echo "skipped arm64: no qemu-aarch64"
elif ! command -v ld.lld > /dev/null 2>&1; then echo "skipped arm64: no ld.lld"
elif ! clang --target=aarch64-linux-gnu -ffreestanding -c -x c /dev/null -o "$tmp/probe.o" 2> /dev/null; then echo "skipped arm64: clang cannot target aarch64"
else
	A="clang --target=aarch64-linux-gnu -ffreestanding -fno-builtin"
	$A -O1 -c test/abi/stub_a64.c -o "$tmp/stub_a64.o"
	for name in ffi_abi ffi_abi_ptr; do
		csrc=test/ok/c/abi.c; [ $name = ffi_abi_ptr ] && csrc=test/ok/c/abi_ptr.c
		for opt in -O0 -O2; do
			if build_objs X_ARCH=1 $name "$tmp/a64_$name" && $A $opt -c $csrc -o "$tmp/a64_c.o" && clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld "$tmp/a64_$name".*.o "$tmp/a64_c.o" "$tmp/stub_a64.o" -o "$tmp/a64_$name.elf" 2> "$tmp/ld.err"; then
				qemu-aarch64 "$tmp/a64_$name.elf" > "$tmp/got" 2>&1
				if want "$tmp/got" $name; then pass=$((pass+1)); else echo "FAIL $name (linux arm64, qemu, C $opt): output differs"; diff test/ok/$name.out "$tmp/got" | head -10; fail=$((fail+1)); fi
			else echo "FAIL $name (linux arm64, C $opt): build failed"; head -5 "$tmp/ld.err"; fail=$((fail+1)); fi
		done
	done
fi
# ---- windows x64 ----
if ! command -v wine > /dev/null 2>&1; then echo "skipped windows: no wine"
elif ! command -v zig > /dev/null 2>&1; then echo "skipped windows: no zig"
else
	for name in ffi_abi ffi_abi_ptr; do
		for mode in "" --release --cc "-j 4" "--release -j 4"; do
			if ./build/pomar build "test/ok/$name.pmr" --quiet --target windows-x64 $mode -o "$tmp/win_$name.exe" 2> "$tmp/ld.err"; then
				WINEDEBUG=-all wine "$tmp/win_$name.exe" > "$tmp/got" 2> /dev/null
				if want "$tmp/got" $name; then pass=$((pass+1)); else echo "FAIL $name (windows x64, wine, ${mode:-debug}): output differs"; diff test/ok/$name.out "$tmp/got" | head -10; fail=$((fail+1)); fi
			else echo "FAIL $name (windows x64, ${mode:-debug}): build failed"; head -5 "$tmp/ld.err"; fail=$((fail+1)); fi
		done
	done
fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
