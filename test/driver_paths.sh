#!/bin/sh
# The commands the driver hands to the shell: a project, an include folder, a define, the object cache
# and the output under paths with spaces, quotes and shell characters; more #c_source files than run at
# once; flags longer than any fixed buffer. Unix only: the names here are not Windows file names.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) echo "0 passed, 0 failed"; exit 0 ;; esac
pass=0; fail=0
tmp=$(mktemp -d)
ok() { pass=$((pass+1)); }
bad() { echo "FAIL test/driver_paths.sh: $1"; sed 's/^/    /' "$tmp/err" | cut -c 1-300 | head -10; fail=$((fail+1)); }
# the compiled C objects go under a path with a space too, and none is there yet
export XDG_CACHE_HOME="$tmp/cache dir"

# 1. preserve the full path and each definition as single compiler arguments
odd="Jan's R&D (build 2) [current]"
d="$tmp/$odd"
mkdir -p "$d/c dir" "$d/inc $odd" "$tmp/out $odd" "$tmp/cwd"
cat > "$d/main.pmr" <<EOF
#c_source("c dir/add one.c", include = "inc $odd", define = "OFFSET=4", define = "WORDS=\"two words\"")

#link("c_add") extern fn c_add(x: int) -> int

fn main() {
    println(#unsafe c_add(10))
}
EOF
printf '#include "scale.h"\nlong long c_add(long long x) { return x * SCALE_BY + OFFSET + (long long)sizeof WORDS; }\n' > "$d/c dir/add one.c"
printf '#define SCALE_BY 3\n' > "$d/inc $odd/scale.h"
cd "$tmp/cwd"
# -j 3: several generated files; --cc: their C through the C compiler
for mode in "" "-j 3" "--cc -j 3"; do
	out="$tmp/out $odd/prog $mode"
	# shellcheck disable=SC2086
	if "$POMAR" build "$d" --quiet $mode -o "$out" 2> "$tmp/err" && [ "$("$out")" = 44 ]; then ok; else bad "a build with odd paths ($mode)"; fi
	if [ -n "$(find "$tmp/out $odd" -type f \( -name '*.c' -o -name '*.o' \) -print)" ]; then bad "generated files left beside the program ($mode)"; fi
done
# The compiler itself may be installed under a path with spaces. A CC command prefix also remains valid.
# The link keeps the name cc: macOS /usr/bin/cc is an xcrun shim that picks its tool by that name.
mkdir -p "$tmp/C compiler"
ln -s "$(command -v cc)" "$tmp/C compiler/cc"
if "$POMAR" build "$d" --quiet "--cc=$tmp/C compiler/cc" -o "$tmp/cc.out" 2> "$tmp/err" && [ "$("$tmp/cc.out")" = 44 ]; then ok; else bad "a compiler path with spaces"; fi
if CC='env cc' "$POMAR" build "$d" --cc --quiet -o "$tmp/prefix.out" 2> "$tmp/err" && [ "$("$tmp/prefix.out")" = 44 ]; then ok; else bad "a multiword CC command"; fi
# --release uses the same output path for generated objects and the LTO link.
if "$POMAR" build "$d" --quiet --release -o "$tmp/out $odd/prog rel" 2> "$tmp/err" && [ "$("$tmp/out $odd/prog rel")" = 44 ]; then ok; else bad "a --release build with odd paths"; fi
# no -o: the program goes beside the file; pomar run names its program after the folder
if (cd "$d" && "$POMAR" build main.pmr --quiet 2> "$tmp/err" && [ "$(./main)" = 44 ]); then ok; else bad "a build beside the file"; fi
if [ "$("$POMAR" run "$d" --quiet 2> "$tmp/err")" = 44 ]; then ok; else bad "pomar run of a folder with an odd name"; fi
if [ "$(uname -s)" = Linux ]; then
	if "$POMAR" build "$d" --quiet --shared -o "$tmp/out $odd/lib, odd.so" 2> "$tmp/err" && [ -f "$tmp/out $odd/lib, odd.so" ]; then ok; else bad "--shared with odd paths"; fi
	# GCC LTO must not take an ld.lld found on PATH (no mold there): PATH holds only gcc posing as the tools.
	if command -v gcc >/dev/null && command -v make >/dev/null; then
		mkdir -p "$tmp/lldpath"
		for t in gcc ld.lld; do ln -sf "$(command -v gcc)" "$tmp/lldpath/$t"; done
		for t in as ld make sh; do ln -sf "$(command -v $t)" "$tmp/lldpath/$t"; done
		if env -u POMAR_NO_FAST_LD PATH="$tmp/lldpath" CC=gcc "$POMAR" build "$d" --quiet --release -j 1 -o "$tmp/gcclld" 2> "$tmp/err" &&
		   [ "$("$tmp/gcclld")" = 44 ]; then ok; else bad "GCC release LTO with ld.lld on PATH"; fi
	fi
	if command -v clang >/dev/null && command -v ld.lld >/dev/null; then
		for jobs in 1 2; do
			if POMAR_NO_FAST_LD=1 CC='clang -fuse-ld=lld' "$POMAR" build "$d" --quiet --release -j "$jobs" -o "$tmp/clang" 2> "$tmp/err" &&
			   [ "$("$tmp/clang")" = 44 ]; then ok; else bad "clang LTO with -j $jobs"; fi
		done
	fi
fi
if command -v clang > /dev/null && command -v wasm-ld > /dev/null; then
	if "$POMAR" build "$d" --quiet --target wasm -o "$tmp/out $odd/prog.wasm" 2> "$tmp/err" && [ -s "$tmp/out $odd/prog.wasm" ]; then ok; else bad "--target wasm with odd paths"; fi
fi
cd "$OLDPWD"

# 2. 300 C files: every one is compiled, or the link lacks a function
d="$tmp/many"; mkdir -p "$d/c"
i=0; calls=""
while [ $i -lt 300 ]; do
	echo "long long part_$i(void) { return $i; }" > "$d/c/part_$i.c"
	calls="$calls + part_$i()"; i=$((i+1))
done
{
	i=0; while [ $i -lt 300 ]; do echo "long long part_$i(void);"; i=$((i+1)); done
	echo "long long c_total(void) { return 0 $calls; }"
} > "$d/c/total.c"
printf '#c_source("c/*.c")\n\n#link("c_total") extern fn c_total() -> int\n\nfn main() {\n    println(#unsafe c_total())\n}\n' > "$d/main.pmr"
if "$POMAR" build "$d" --quiet -o "$tmp/many.out" 2> "$tmp/err" && [ "$("$tmp/many.out")" = 44850 ]; then ok; else bad "300 #c_source files"; fi

# 3. 12 include folders with long names: the flags pass 8 KB, and the header is in the last one
d="$tmp/long"; mkdir -p "$d/c"
long=$(printf '%0200d' 0)
incs=""; i=0
while [ $i -lt 12 ]; do mkdir -p "$d/inc_$i/$long/$long/$long"; incs="$incs, include = \"inc_$i/$long/$long/$long\""; i=$((i+1)); done
printf '#define LAST 7\n' > "$d/inc_11/$long/$long/$long/last.h"
printf '#include "last.h"\nlong long c_last(void) { return LAST; }\n' > "$d/c/last.c"
printf '#c_source("c/last.c"%s)\n\n#link("c_last") extern fn c_last() -> int\n\nfn main() {\n    println(#unsafe c_last())\n}\n' "$incs" > "$d/main.pmr"
if "$POMAR" build "$d" --quiet -o "$tmp/long.out" 2> "$tmp/err" && [ "$("$tmp/long.out")" = 7 ]; then ok; else bad "flags longer than 8 KB"; fi

# 4. macOS: a library and a header under Homebrew's prefix are found with no flags
if [ "$(uname -s)" = Darwin ]; then
	brew="$tmp/brew $odd"; d="$tmp/brewed"; mkdir -p "$brew/include" "$brew/lib" "$d"
	printf '#define BREWED 5\n' > "$brew/include/brewed.h"
	printf 'long long c_brewed(void) { return 6; }\n' > "$tmp/brewed.c"
	cc -c "$tmp/brewed.c" -o "$tmp/brewed.o" && ar rc "$brew/lib/libbrewed.a" "$tmp/brewed.o"
	printf '#include <brewed.h>\nlong long c_glue(void) { return BREWED; }\n' > "$d/glue.c"
	printf '#library("brewed")\n#c_source("glue.c")\n\n#link("c_glue") extern fn c_glue() -> int\n#link("c_brewed") extern fn c_brewed() -> int\n\nfn main() {\n    println(#unsafe c_glue() + #unsafe c_brewed())\n}\n' > "$d/main.pmr"
	if HOMEBREW_PREFIX="$brew" "$POMAR" build "$d" --quiet -o "$tmp/brewed.out" 2> "$tmp/err" && [ "$("$tmp/brewed.out")" = 11 ]; then ok; else bad "a library under Homebrew's prefix"; fi
fi

# 5. pomar test vendor/pair loads a (it has tests) by the cwd-relative path, and b_test.pmr imports "vendor/pair/a":
#    one module, so its C is linked once
v="$tmp/proj/vendor/pair"; mkdir -p "$v/c"
printf 'long long c_three(void) { return 3; }\n' > "$v/c/three.c"
printf '#c_source("c/three.c")\n\n#link("c_three") pub extern fn three() -> int\n' > "$v/a.pmr"
printf 'fn test_three() {\n    assert(#unsafe three() == 3)\n}\n' > "$v/a_test.pmr"
printf 'pub fn four() -> int {\n    return 4\n}\n' > "$v/b.pmr"
printf 'import "vendor/pair/a"\n\nfn test_both() {\n    assert(#unsafe a::three() + four() == 7)\n}\n' > "$v/b_test.pmr"
if (cd "$tmp/proj" && POMAR_VENDOR="$tmp/proj/vendor" "$POMAR" test vendor/pair > /dev/null 2> "$tmp/err"); then ok; else bad "a vendor test that imports a module of its own run"; fi

# File 0 waits for file 2 to start. With -j 2 that requires reusing file 1's slot.
awk 'BEGIN {
	for (i = 0; i < 512; i++) {
		print "fn part_" i "(v: int) -> int {\n    let offsets: Array[int] = [1, 2, 3, 4]\n    return v + offsets[v % 4]\n}"
	}
	print "fn main() {\n    let mut total = 0"
	for (i = 0; i < 512; i++) print "    set total = part_" i "(total)"
	print "    println(total)\n}"
}' > "$tmp/window.pmr"
cat > "$tmp/window-cc" <<'EOF'
#!/bin/sh
for arg do
	case $arg in
		*.0.c)
			i=0
			while [ ! -f "$gate" ] && [ "$i" -lt 200 ]; do sleep 0.05; i=$((i+1)); done
			[ -f "$gate" ] || { echo "file 2 never started" >&2; exit 1; } ;;
		*.2.c) touch "$gate" ;;
	esac
done
exec cc "$@"
EOF
chmod +x "$tmp/window-cc"
if gate="$tmp/file2" "$POMAR" build "$tmp/window.pmr" "--cc=$tmp/window-cc" --emit-c --no-stack-trace -j 2 -o "$tmp/window" 2> "$tmp/err" &&
   [ "$("$tmp/window")" = 2043 ]; then ok; else bad "reuse the first available C compiler slot"; fi
for f in "$tmp"/window.*.c; do
	if grep -q '\.Larray_' "$f" && ! grep -Eq '\.Larray_[0-9]+_0"' "$f"; then bad "literal numbering in $(basename "$f")"; fi
done

# A cold cc probe and its warm cache serve both small and large direct mold links.
if [ "$(uname -s)" = Linux ]; then
	mkdir -p "$tmp/link-bin"
	cat > "$tmp/link-bin/cc" <<'EOF'
#!/bin/sh
[ "$1" = '-###' ] || exit 1
echo probe >> "$link_probes"
printf ' "%s/mold" "%s" --gc-sections pomar-probe-in.o -o pomar-probe-out\n' "$link_bin" "${3#-Wl,}" >&2
EOF
	cat > "$tmp/link-bin/mold" <<'EOF'
#!/bin/sh
printf '%s\n' "$@" > "$link_args"
# the objects on disk beside the output (its last argument) while mold runs: what a correct link must name
for out do :; done
n=0
while [ -f "$out.$n.o" ]; do echo "$out.$n.o"; n=$((n+1)); done > "$link_objs"
EOF
	chmod +x "$tmp/link-bin/cc" "$tmp/link-bin/mold"
	dd if=/dev/zero of="$tmp/payload" bs=1048576 count=5 2> "$tmp/err"
	cat > "$tmp/large.pmr" <<'EOF'
fn main() {
    println(Str.from_bytes(#embed("payload")))
}
EOF
	# CPUs this process may run on, as the kernel lists them (what sched_getaffinity counts)
	allowed_cpus() {
		sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status 2>/dev/null | tr ',' '\n' |
			awk -F- 'NF == 2 { for (i = $1; i <= $2; i++) print i } NF == 1 && $1 != "" { print $1 }'
	}
	# The first n allowed CPUs as a taskset list, empty when there are fewer
	first_cpus() {
		allowed_cpus | head -n "$1" | awk -v n="$1" '{ l = l (NR > 1 ? "," : "") $1 } END { if (NR == n) print l }'
	}
	# A mask wider than cpu_set_t (1024 CPUs) makes the driver's affinity query fail, so it keeps four threads
	mask_fits=$([ "$(getconf _NPROCESSORS_CONF 2>/dev/null || echo 4096)" -le 1024 ] && echo 1 || echo 0)
	# direct_threads N [pin] build-args...: the whole recorded linker argv, N threads; pin is a CPU list or empty
	direct_threads() {
		expected=$1 pin=$2
		shift 2
		rm -f "$tmp/link-args" "$tmp/link-objs"
		(unset CC POMAR_NO_FAST_LD
		 export link_bin="$tmp/link-bin" link_probes="$tmp/link-probes" link_args="$tmp/link-args" link_objs="$tmp/link-objs"
		 PATH="$link_bin:$PATH" XDG_CACHE_HOME="$tmp/link-cache"
		 if [ -n "$pin" ]; then taskset -c "$pin" "$POMAR" build "$@" --quiet -o "$tmp/direct"
		 else "$POMAR" build "$@" --quiet -o "$tmp/direct"; fi) 2> "$tmp/err" || return 1
		rt="$(dirname "$(readlink -f "$POMAR")")/rt.o"   # Linux finds the compiler through /proc/self/exe
		[ -s "$tmp/link-objs" ] || { echo "no generated object beside the output when mold ran" >> "$tmp/err"; return 1; }
		{ echo "--thread-count=$expected"; echo --gc-sections; cat "$tmp/link-objs"
		  echo "$rt"; printf '%s\n' -lm -lpthread -o "$tmp/direct"; } > "$tmp/want-args"
		cmp -s "$tmp/want-args" "$tmp/link-args" && return 0
		echo "linker arguments differ (want <, got >):" >> "$tmp/err"
		diff "$tmp/want-args" "$tmp/link-args" >> "$tmp/err" 2>&1
		return 1
	}
	if direct_threads 4 "" examples/01_hello.pmr -j 8; then ok; else bad "four mold threads for Hello (cold)"; fi
	ncpu=$(allowed_cpus | wc -l)
	if [ "$ncpu" -ge 8 ] && [ "$mask_fits" = 1 ]; then
		if direct_threads 8 "" "$tmp/large.pmr"; then ok; else bad "eight mold threads for a large debug link (warm)"; fi
	fi
	if direct_threads 4 "" examples/01_hello.pmr; then ok; else bad "four mold threads for Hello (warm)"; fi
	if direct_threads 4 "" "$tmp/large.pmr" -j 2; then ok; else bad "four mold threads with -j 2 (warm)"; fi
	# the affinity mask, not the machine's CPU count, decides
	if command -v taskset > /dev/null 2>&1; then
		pin4=$(first_cpus 4); pin8=$(first_cpus 8)
		if [ -n "$pin4" ]; then
			if direct_threads 4 "$pin4" "$tmp/large.pmr"; then ok; else bad "four mold threads for a large link pinned to four CPUs"; fi
		fi
		if [ -n "$pin8" ] && [ "$mask_fits" = 1 ]; then
			if direct_threads 8 "$pin8" "$tmp/large.pmr"; then ok; else bad "eight mold threads for a large link pinned to eight CPUs"; fi
			if direct_threads 4 "$pin8" examples/01_hello.pmr; then ok; else bad "four mold threads for Hello pinned to eight CPUs"; fi
		fi
	fi
	if [ "$(cat "$tmp/link-probes")" = probe ]; then ok; else bad "one cc probe for all direct links"; fi
fi

# 6. --help / -h exits 0 with usage on stdout for every subcommand; unknown flags exit 2
for sub in "" version doctor fmt api audit build run check test help; do
	for flag in --help -h; do
		# shellcheck disable=SC2086
		"$POMAR" $sub $flag > "$tmp/help.out" 2> "$tmp/err"; got=$?
		if [ "$got" = 0 ] && grep -q '^usage: ' "$tmp/help.out"; then ok; else bad "pomar $sub $flag exited $got (want 0 with usage)"; fi
	done
done
for args in "build -o out --help" "check --os linux --help" "fmt --check --help" "api std/os --help" "audit . --help"; do
	# shellcheck disable=SC2086
	"$POMAR" $args > "$tmp/help.out" 2> "$tmp/err"; got=$?
	if [ "$got" = 0 ] && grep -q '^usage: ' "$tmp/help.out"; then ok; else bad "pomar $args exited $got (want 0 with usage)"; fi
done
for args in "--bogus" "version --bogus" "doctor --bogus" "fmt --bogus" "api --bogus" "audit --bogus" "build --bogus" "run --bogus" "check --bogus" "test --bogus"; do
	# shellcheck disable=SC2086
	"$POMAR" $args > /dev/null 2> "$tmp/err"; got=$?
	if [ "$got" = 2 ]; then ok; else bad "pomar $args exited $got (want 2)"; fi
done

# 7. a folder module checked or tested as . or by a single file from inside its own folder
fm="$tmp/fmod"; mkdir -p "$fm"
printf 'pub fn answer() -> int { return helper() }\nfn main() { println(answer()) }\n' > "$fm/fmod.pmr"
printf 'fn helper() -> int { return 42 }\n' > "$fm/helper.pmr"
printf 'fn test_answer() { assert(answer() == 42) }\n' > "$fm/fmod_test.pmr"
if (cd "$fm" && "$POMAR" check . --deny-warnings --quiet 2> "$tmp/err"); then ok; else bad "pomar check . inside a folder module"; fi
if (cd "$fm" && "$POMAR" check fmod.pmr --deny-warnings --quiet 2> "$tmp/err"); then ok; else bad "pomar check file.pmr inside a folder module"; fi
if (cd "$fm" && "$POMAR" test . > /dev/null 2> "$tmp/err"); then ok; else bad "pomar test . inside a folder module"; fi

rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
