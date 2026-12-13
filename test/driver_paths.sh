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

rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
