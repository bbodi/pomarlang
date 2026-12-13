#!/bin/sh
# --target android-*: programs, #c_source C among them, build for both processors, debug and --release,
# and --shared libraries export pomar_main alone under their own SONAME. Needs Android's NDK (doc/android.md).
# With a device or an x86-64 emulator that adb reaches, the x64 builds also run there: test/project_android
# and test/shared, through a loader the NDK's clang builds. The whole suite runs there with
# FLAGS="--target android-x64" RUN=rt/android/adb-run.sh test/run.sh
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
command -v file >/dev/null || { echo "skipped: no file command"; exit 0; }
command -v readelf >/dev/null || { echo "skipped: no readelf"; exit 0; }
pass=0; fail=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf 'fn main() { println("hi") }\n' > "$tmp/probe.pmr"
if ! $POMAR build "$tmp/probe.pmr" --quiet --target android-x64 -o "$tmp/probe" 2> "$tmp/err"; then
	if grep -q "needs Android's NDK" "$tmp/err"; then echo "skipped: no Android NDK"; exit 0; fi
	cat "$tmp/err"; echo "0 passed, 1 failed"; exit 1
fi
adb=$(command -v adb || echo "${ANDROID_HOME:-$HOME/Android/Sdk}/platform-tools/adb")
device=0; [ -x "$adb" ] && [ "$("$adb" get-state 2>/dev/null)" = device ] && device=1
for t in "android-arm64:ELF 64-bit.*aarch64.*Android" "android-x64:ELF 64-bit.*x86-64.*Android"; do
	target=${t%%:*}; want=${t#*:}
	for f in test/ok/c_source.pmr test/ok/ffi_structs.pmr test/ok/thread_basic.pmr test/project_android; do
		for mode in "" "--release -j 2"; do
			if ! $POMAR build "$f" --quiet --target $target $mode -o "$tmp/prog" 2> "$tmp/err"; then
				echo "FAIL $f --target $target $mode: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1)); continue
			fi
			if file "$tmp/prog" | grep -q "$want"; then pass=$((pass+1)); else echo "FAIL $f --target $target $mode: $(file -b "$tmp/prog")"; fail=$((fail+1)); fi
		done
	done
	for mode in "" "--release -j 1"; do
		if $POMAR build test/shared/lib.pmr --shared --quiet --target $target $mode -o "$tmp/libshared.so" 2> "$tmp/err" &&
			[ "$(readelf --dyn-syms -W "$tmp/libshared.so" | awk '$5 == "GLOBAL" && $7 != "UND" {print $8}')" = pomar_main ] &&
			readelf -d "$tmp/libshared.so" | grep -q 'soname: \[libshared.so\]'; then pass=$((pass+1))
		else echo "FAIL test/shared --target $target $mode"; cat "$tmp/err"; fail=$((fail+1)); fi
	done
done
if [ $device = 1 ]; then
	if $POMAR run test/project_android --quiet --target android-x64 | cmp -s - test/project_android/expected.android.out; then pass=$((pass+1)); else echo "FAIL test/project_android on the device"; fail=$((fail+1)); fi
	# the loader, by the NDK's clang
	ndk=$(ls -d "${ANDROID_NDK_HOME:-${ANDROID_HOME:-$HOME/Android/Sdk}/ndk/$(ls "${ANDROID_HOME:-$HOME/Android/Sdk}/ndk" 2>/dev/null | sort -V | tail -n 1)}" 2>/dev/null)
	clang="$ndk/toolchains/llvm/prebuilt/$(uname -s | tr A-Z a-z)-x86_64/bin/x86_64-linux-android29-clang"
	if [ -x "$clang" ] && "$clang" test/shared/loader.c -o "$tmp/loader" && $POMAR build test/shared/lib.pmr --shared --quiet --target android-x64 -o "$tmp/libshared.so"; then
		"$adb" push "$tmp/loader" "$tmp/libshared.so" /data/local/tmp/ > /dev/null 2>&1
		"$adb" shell 'cd /data/local/tmp && ./loader ./libshared.so' > "$tmp/got" 2>&1
		if cmp -s "$tmp/got" test/shared/expected.out; then pass=$((pass+1)); else echo "FAIL test/shared on the device"; diff test/shared/expected.out "$tmp/got"; fail=$((fail+1)); fi
		"$adb" shell 'cd /data/local/tmp && ./loader ./libshared.so x' > "$tmp/got" 2>&1
		if [ $? = 101 ] && cmp -s "$tmp/got" test/shared/expected_panic.out; then pass=$((pass+1)); else echo "FAIL test/shared's panic on the device"; diff test/shared/expected_panic.out "$tmp/got"; fail=$((fail+1)); fi
		"$adb" shell rm -f /data/local/tmp/loader /data/local/tmp/libshared.so > /dev/null 2>&1
	else echo "FAIL the loader for the device does not build"; fail=$((fail+1)); fi
else echo "no device or emulator: built only"; fi
echo "$pass passed, $fail failed"
[ $fail = 0 ]
