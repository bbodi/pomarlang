#!/bin/sh
# pomar check --fix: each warning it answers, the shapes it must leave alone, and when it writes nothing.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
pass=0; fail=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
: > "$tmp/log"
ok() { pass=$((pass+1)); }
bad() { echo "FAIL test/check_fix.sh: $1"; sed 's/^/    /' "$tmp/log" | cut -c 1-300 | head -20; fail=$((fail+1)); }
same() { if diff "$1" "$2" > "$tmp/log" 2>&1; then ok; else bad "$3"; fi; }
code() {   # code WANT LABEL args...: the exit code of pomar
	want=$1 label=$2; shift 2
	"$POMAR" "$@" > "$tmp/log" 2>&1; got=$?
	if [ $got = "$want" ]; then ok; else bad "$label: exit code $got, want $want"; fi
}
said() { if grep -Fq -- "$1" "$tmp/log"; then ok; else bad "no line with: $1"; fi; }

# 1. every fixable warning. The comments stay, and a file in fmt's form stays in it
mkdir "$tmp/all"
cat > "$tmp/all/main.pmr" <<'EOF2'
// a header
import "std/math"
import "std/mem"
import "std/os" // why os
import "std/op"
import "std/path"

fn find(key: int) -> ?int {
    if key > 0 { return some(key) }
    return none
}

fn same(left: Str, right: Str) -> bool { return left.equal(right) }

fn differ(left: Str, right: Str) -> bool { return not left.equal(right) }

fn fallback(name: ?Str, word: Str) -> bool { return word.equal(name orelse "?") and equal(word, "a") }

fn nested(left: Str, right: Str) -> bool { return (left.equal(right)) == left.trim().equal(right.trim()) }

fn first(key: int) -> int {
    let near = find(key) orelse { return 0 } // zero
    let other = find(near) orelse { panic("no other") }
    for step in 0..3 {
        let here = find(step) orelse { continue }
        let next = find(here - 1) orelse { break }
        println(next)
    }
    return near + other
}

fn show(key: int) {
    let found = find(key) orelse { return }
    println(found)
}

#alloc fn main() {
    let mut arena = #alloc mem::Arena.create(1 * mem::MB)
    let mut memory = mut arena.allocator()
    let mut items = Array[int].with_cap(&mut memory, 8)
    push(&mut items, &mut memory, 3) // three
    push(&mut items, &mut memory, find(1) orelse { 4 })
    println(pop(&mut items) orelse 0)
    clear(&mut items)
    let mut text = String.with_cap(&mut memory, 16)
    push_str(&mut text, &mut memory, "ab")
    println(text.as_str() == "ab", "ab" != text.as_str(), text.as_str() == text.as_str())
    println("${same("a", "b")} ${"x".equal("x")}", differ("a", "b"), fallback(none, "a"), nested("a", "b"))
    let mut rounds = 0
    while true { // again
        set rounds += 1
        if rounds > 2 { break }
    }
    show(first(1))
    println(path::base("a/b"))
}
EOF2
"$POMAR" fmt "$tmp/all/main.pmr" > /dev/null
"$POMAR" run "$tmp/all/main.pmr" --quiet > "$tmp/before" 2> /dev/null
code 0 "fix every warning" check "$tmp/all/main.pmr" --fix --deny-warnings --quiet
said "fixed $tmp/all/main.pmr: "
sed 's/  */ /g' "$tmp/all/main.pmr" > "$tmp/got"
cat > "$tmp/want" <<'EOF2'
// a header
// why os
import "std/path"

fn find(key: int) -> ?int {
 if key > 0 { return some(key) }
 return none
}

fn same(left: Str, right: Str) -> bool { return left == right }

fn differ(left: Str, right: Str) -> bool { return not (left == right) }

fn fallback(name: ?Str, word: Str) -> bool { return word == (name orelse "?") and word == "a" }

fn nested(left: Str, right: Str) -> bool { return (left == right) == (left.trim() == right.trim()) }

fn first(key: int) -> int {
 let near = find(key) orelse return 0 // zero
 let other = find(near) orelse panic("no other")
 for step in 0..3 {
 let here = find(step) orelse continue
 let next = find(here - 1) orelse break
 println(next)
 }
 return near + other
}

fn show(key: int) {
 let found = find(key) orelse return
 println(found)
}

#alloc fn main() {
 let mut arena = #alloc mem::Arena.create(1 * mem::MB)
 let mut memory = mut arena.allocator()
 let mut items = Array[int].with_cap(&mut memory, 8)
 mut items.push(&mut memory, 3) // three
 mut items.push(&mut memory, find(1) orelse 4)
 println(mut items.pop() orelse 0)
 mut items.clear()
 let mut text = String.with_cap(&mut memory, 16)
 mut text.push_str(&mut memory, "ab")
 println(text == "ab", "ab" != text, text == text)
 println("${same("a", "b")} ${"x" == "x"}", differ("a", "b"), fallback(none, "a"), nested("a", "b"))
 let mut rounds = 0
 loop { // again
 set rounds += 1
 if rounds > 2 { break }
 }
 show(first(1))
 println(path::base("a/b"))
}
EOF2
same "$tmp/want" "$tmp/got" "the fixed text"
code 0 "the fixed file is in fmt's form" fmt --check "$tmp/all/main.pmr"
"$POMAR" run "$tmp/all/main.pmr" --quiet > "$tmp/after" 2> /dev/null
same "$tmp/before" "$tmp/after" "the fixed program prints what it did"
cp "$tmp/all/main.pmr" "$tmp/once"
code 0 "a second run" check "$tmp/all/main.pmr" --fix --deny-warnings --quiet
said "0 fixes in 0 files"
same "$tmp/once" "$tmp/all/main.pmr" "a second run changes nothing"

# 2. what looks the same and is not: pointers compare by address, a generic has other types elsewhere, a warning with no
#    one answer. The warnings stay, and --deny-warnings fails on them
mkdir "$tmp/keep"
cat > "$tmp/keep/main.pmr" <<'EOF2'
fn texts(left: *String, right: *String) -> bool { return left.as_str() == right.as_str() }

fn views(left: *Str, right: *Str) -> bool { return left.equal(right) }

// in another instance as_str may be some other function
fn generic[T](left: T, right: Str) -> bool { return left.as_str() == right }

fn wide(text: Str, bold: bool) -> int { return if bold then text.len() else 0 }

#alloc fn main() {
    let mut arena = #alloc mem::Arena.create(1 * mem::MB)
    let mut memory = mut arena.allocator()
    println(texts, views, wide("a", true), generic(String.with_cap(&mut memory, 8), "a"))
}
EOF2
cp "$tmp/keep/main.pmr" "$tmp/once"
code 1 "warnings without a safe fix, denied" check "$tmp/keep/main.pmr" --fix --deny-warnings --quiet
said "a bare true says nothing"
said "drop the .as_str()"
same "$tmp/once" "$tmp/keep/main.pmr" "shapes with no safe fix"
code 0 "warnings without a safe fix" check "$tmp/keep/main.pmr" --fix --quiet

# 3. an import only another OS's file of the module names: shared file keeps it with no warning; OS-specific dead import is removed
mkdir "$tmp/oses"
printf 'import "std/path"\n\npub fn sep() -> int { return family() }\n' > "$tmp/oses/sys.pmr"
printf 'import "std/math"\n\nfn family() -> int { return 1 }\n' > "$tmp/oses/sys_linux.pmr"
printf 'fn family() -> int { return 1 }\n' > "$tmp/oses/sys_macos.pmr"
printf 'fn family() -> int { return path::base("a/b").len() + int(math::floor(1.0)) }\n' > "$tmp/oses/sys_windows.pmr"
printf 'import "sys"\n\nfn main() { println(sys::sep()) }\n' > "$tmp/oses/main.pmr"
cp "$tmp/oses/sys.pmr" "$tmp/once"
code 0 "an import of another OS's file" check "$tmp/oses" --fix --os linux --deny-warnings --quiet
same "$tmp/once" "$tmp/oses/sys.pmr" "an import another OS's file names"
printf 'fn family() -> int { return 1 }\n' > "$tmp/want"
same "$tmp/want" "$tmp/oses/sys_linux.pmr" "an unused import in an OS-specific file is removed"

# 4. a folder: every file under it, none outside it, and a file not in fmt's form is not formatted
mkdir -p "$tmp/tree/app/lib" "$tmp/tree/other"
printf 'pub fn spin() {\n    while true { break }\n}\n' > "$tmp/tree/other/far.pmr"
printf 'pub fn turn( ) {\n  while true { break }\n}\n' > "$tmp/tree/app/lib/near.pmr"
printf 'import "lib/near"\nimport "../other/far"\n\nfn main() {\n    near::turn()\n    far::spin()\n}\n' > "$tmp/tree/app/main.pmr"
cp "$tmp/tree/other/far.pmr" "$tmp/once"
code 0 "a folder" check "$tmp/tree/app" --fix --quiet
same "$tmp/once" "$tmp/tree/other/far.pmr" "a file outside the folder"
printf 'pub fn turn( ) {\n  loop { break }\n}\n' > "$tmp/want"
same "$tmp/want" "$tmp/tree/app/lib/near.pmr" "a file under the folder"

# 5. an error anywhere: nothing is written
mkdir "$tmp/broken"
printf 'pub fn spin() {\n    while true { break }\n}\n' > "$tmp/broken/spin.pmr"
cp "$tmp/broken/spin.pmr" "$tmp/once"
for wrong in 'let count: int = "x"' 'let = ='; do
	printf 'import "spin"\nimport "std/math"\n\nfn main() {\n    %s\n    spin::spin()\n}\n' "$wrong" > "$tmp/broken/main.pmr"
	cp "$tmp/broken/main.pmr" "$tmp/main"
	code 1 "a program with an error ($wrong)" check "$tmp/broken/main.pmr" --fix --quiet
	said "--fix changes no file while there are errors"
	same "$tmp/main" "$tmp/broken/main.pmr" "a file with an error ($wrong)"
	same "$tmp/once" "$tmp/broken/spin.pmr" "a file beside one with an error ($wrong)"
done

# 6. a file that cannot be written stays whole; a link and the permissions are kept
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) ;; *)
	mkdir "$tmp/modes"
	printf 'fn main() {\n    while true { break }\n}\n' > "$tmp/modes/real.pmr"
	cp "$tmp/modes/real.pmr" "$tmp/once"
	ln -s real.pmr "$tmp/modes/main.pmr"
	chmod 444 "$tmp/modes/real.pmr"
	if [ "$(id -u)" != 0 ]; then
		code 1 "a read-only file" check "$tmp/modes/main.pmr" --fix --quiet
		said "--fix cannot write"
		same "$tmp/once" "$tmp/modes/real.pmr" "a read-only file"
	fi
	chmod 640 "$tmp/modes/real.pmr"
	code 0 "a linked file" check "$tmp/modes/main.pmr" --fix --deny-warnings --quiet
	if [ -L "$tmp/modes/main.pmr" ] && ls -l "$tmp/modes/real.pmr" | grep -q '^-rw-r-----'; then ok; else bad "a link and its file's permissions"; fi
	if [ "$(ls "$tmp/modes" | wc -l)" -eq 2 ]; then ok; else bad "a temporary file left beside the source"; fi
esac

# 7. one file imported under two paths is fixed and written once
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) ;; *)
	mkdir "$tmp/twice"
	printf 'pub fn spin() {\n    while true { break }\n}\n' > "$tmp/twice/shared.pmr"
	ln -s shared.pmr "$tmp/twice/alias.pmr"
	printf 'import "shared"\nimport "alias"\n\nfn main() {\n    shared::spin()\n    alias::spin()\n}\n' > "$tmp/twice/main.pmr"
	code 0 "a file under two paths" check "$tmp/twice" --fix --deny-warnings --quiet
	said "1 fix in 1 file"
	printf 'pub fn spin() {\n    loop { break }\n}\n' > "$tmp/want"
	same "$tmp/want" "$tmp/twice/shared.pmr" "a file under two paths"
esac

# 8. fixes inside each other take a round each: the ones left after the last round are said, and a second run makes them
mkdir "$tmp/deep"
nested='"a"'
for level in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18; do nested="word($nested.equal(\"b\"))"; done
printf 'fn word(yes: bool) -> Str { return if yes then "a" else "b" }\n\nfn main() { println(%s) }\n' "$nested" > "$tmp/deep/main.pmr"
code 0 "more rounds than one run makes" check "$tmp/deep/main.pmr" --fix --quiet
said "pomar check --fix: stopped after 16 rounds; run again for the remaining fixes"
said "16 fixes in 1 file"
code 0 "the run after it" check "$tmp/deep/main.pmr" --fix --deny-warnings --quiet
said "2 fixes in 1 file"
if grep -q "stopped after" "$tmp/log"; then bad "a run that made every fix says it stopped"; else ok; fi

# 9. the flag is check's alone
for cmd in build run test; do code 2 "--fix on pomar $cmd" "$cmd" "$tmp/all/main.pmr" --fix; done
code 2 "--fix with --watch" check "$tmp/all/main.pmr" --fix --watch

echo "$pass passed, $fail failed"
[ $fail = 0 ]
