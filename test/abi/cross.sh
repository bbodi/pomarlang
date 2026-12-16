#!/bin/sh
# The ABI matrix on the platforms this machine is not. Windows x64: pomar --target windows-x64 under
# wine, in each build mode. Linux arm64 under qemu-aarch64: a compiler copy stops after generating objects,
# clang builds the C side, and they link with a small freestanding runtime (stub_a64.c: output and
# exit only).
# Each case is skipped, and says why, when a tool is missing. Last line: "N passed, M failed".
cd "$(dirname "$0")/../.."
here=$PWD
tmp=$(mktemp -d)
pass=0; fail=0
if [ -z "${TINYGEN:-}" ]; then
    for cand in tinygen ../tinygen ../../tinygen; do
        [ -f "$cand/include/tinygen.h" ] && { TINYGEN="$cand"; break; }
    done
    TINYGEN="${TINYGEN:-../tinygen}"
fi
command -v cc >/dev/null 2>&1 || { echo "skipped: no cc"; echo "0 passed, 0 failed"; rm -rf "$tmp"; exit 0; }
# The freestanding cases supply their own runtime and linker.
mkdir -p "$tmp/pomar/build"; cp -r src "$tmp/pomar/src"
sed 's/if (setup_toolchain(&opt, cross, &b)) return 1;/return generate(\&opt, \&b);/' src/main.c > "$tmp/pomar/src/main.c"
if ! grep -Fq 'return generate(&opt, &b);' "$tmp/pomar/src/main.c"; then
	echo "FAIL test/abi/cross.sh: cannot locate object generation in src/main.c"
	echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
fi
if ! cc -std=c99 -O1 -w -D_DEFAULT_SOURCE -I"$TINYGEN/include" "$tmp/pomar/src"/*.c build/tinygen.o -lpthread -o "$tmp/pomar/build/pomar" 2> "$tmp/cc.err"; then
	echo "FAIL test/abi/cross.sh: cannot build the cross compiler copy"; head -5 "$tmp/cc.err"; echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
fi
want() { cmp -s "test/ok/$2.out" "$1" ; }
# the cases run at once, each in its own folder; job starts one, its output and status land in $tmp/res
mkdir "$tmp/res"; njob=0
job() {
	njob=$((njob+1)); r="$tmp/res/$(printf %02d $njob)"
	{ "$@" > "$r" 2>&1; echo $? > "$r.code"; } &
}
a64_case() {  # name, C optimization
	name=$1; opt=$2; d="$tmp/a64_${name}$opt"; mkdir "$d"
	csrc=test/ok/c/abi.c; [ $name = ffi_abi_ptr ] && csrc=test/ok/c/abi_ptr.c
	if { POMAR_STD="$here/std" POMAR_VENDOR="$here/vendor" "$tmp/pomar/build/pomar" build "test/ok/$name.pmr" --target linux-arm64 --quiet -j 3 -o "$d/p" &&
	     $A $opt -c "$csrc" -o "$d/c.o" &&
	     clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld "$d/p".*.o "$d/c.o" "$tmp/stub_a64.o" -o "$d/p.elf"; } 2> "$d/build.err"; then
		qemu-aarch64 "$d/p.elf" > "$d/got" 2>&1 || { echo "FAIL $name (linux arm64, qemu, C $opt): qemu exited $?"; tail -5 "$d/got"; return 1; }
		if want "$d/got" $name; then return 0; fi
		echo "FAIL $name (linux arm64, qemu, C $opt): output differs"; diff test/ok/$name.out "$d/got" | head -10; return 1
	fi
	echo "FAIL $name (linux arm64, C $opt): build failed"; head -5 "$d/build.err"; return 1
}
win_case() {  # name, build flags
	name=$1; mode=$2; d=$(mktemp -d "$tmp/win.XXXXXX")
	if ./build/pomar build "test/ok/$name.pmr" --quiet --target windows-x64 $mode -o "$d/p.exe" 2> "$d/ld.err"; then
		WINEDEBUG=-all wine "$d/p.exe" > "$d/got" 2> /dev/null
		if want "$d/got" $name; then return 0; fi
		echo "FAIL $name (windows x64, wine, ${mode:-debug}): output differs"; diff test/ok/$name.out "$d/got" | head -10; return 1
	fi
	echo "FAIL $name (windows x64, ${mode:-debug}): build failed"; head -5 "$d/ld.err"; return 1
}
win_all() {  # one wine at a time: a wine run peaks at several GB
	st=0
	for name in ffi_abi ffi_abi_ptr; do
		for mode in "" --release --cc "-j 4" "--release -j 4"; do
			if win_case $name "$mode"; then echo "@@ pass"; else echo "@@ fail"; st=1; fi
		done
	done
	return $st
}
# ---- linux arm64 ----
if ! command -v qemu-aarch64 > /dev/null 2>&1; then echo "skipped arm64: no qemu-aarch64"
elif ! command -v ld.lld > /dev/null 2>&1; then echo "skipped arm64: no ld.lld"
elif ! clang --target=aarch64-linux-gnu -ffreestanding -c -x c /dev/null -o "$tmp/probe.o" 2> /dev/null; then echo "skipped arm64: clang cannot target aarch64"
else
	A="clang --target=aarch64-linux-gnu -ffreestanding -fno-builtin"
	$A -O1 -c test/abi/stub_a64.c -o "$tmp/stub_a64.o"
	for name in ffi_abi ffi_abi_ptr; do
		for opt in -O0 -O2; do job a64_case $name $opt; done
	done
fi
# ---- windows x64 ----
if ! command -v wine > /dev/null 2>&1; then echo "skipped windows: no wine"
elif ! command -v zig > /dev/null 2>&1; then echo "skipped windows: no zig"
else
	job win_all
fi
wait
for c in "$tmp"/res/*.code; do
	[ -f "$c" ] || continue
	r=${c%.code}
	if grep -q '^@@ ' "$r"; then  # win_all: an "@@ pass|fail" line per case
		grep -v '^@@ ' "$r"; pass=$((pass+$(grep -c '^@@ pass' "$r"))); fail=$((fail+$(grep -c '^@@ fail' "$r")))
	else
		cat "$r"; if [ "$(cat "$c")" = 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
	fi
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
