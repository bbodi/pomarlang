#!/bin/sh
# --target: each program here, #c_source C among them, builds for each machine,
# debug and --release, and comes out in that machine's format. Needs zig on PATH.
# Running them is up to you: FLAGS="--target linux-arm64" RUN=qemu-aarch64 test/run.sh
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
command -v zig >/dev/null || { echo "skipped: no zig"; exit 0; }
command -v file >/dev/null || { echo "skipped: no file command"; exit 0; }
pass=0; fail=0
tmp=$(mktemp -d)
for t in "linux-x64:ELF 64-bit.*x86-64" "linux-arm64:ELF 64-bit.*aarch64" "macos-x64:Mach-O 64-bit x86_64 executable" "macos-arm64:Mach-O 64-bit arm64 executable" "windows-x64:PE32+ executable.*x86-64"; do
	target=${t%%:*}; want=${t#*:}
	for f in test/ok/abort_assert.pmr test/ok/c_source.pmr test/ok/ffi_structs.pmr test/ok/thread_basic.pmr test/project; do
		[ -e "$f" ] || continue
		for mode in "" --release; do
			if ! $POMAR build "$f" --quiet --target $target $mode -o "$tmp/prog" 2> "$tmp/err"; then
				echo "FAIL $f --target $target $mode: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1)); continue
			fi
			if file "$tmp/prog" | grep -q "$want"; then pass=$((pass+1)); else echo "FAIL $f --target $target $mode: $(file -b "$tmp/prog")"; fail=$((fail+1)); fi
		done
	done
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
