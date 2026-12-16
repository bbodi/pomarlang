#!/bin/sh
# Unix TMPDIR handling: custom TMPDIR with spaces, cleanup on success and failure,
# preservation of unrelated files, unset/empty fallback to /tmp, and clear errors
# when an explicit TMPDIR is unusable.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) echo "0 passed, 0 failed"; exit 0 ;; esac

pass=0; fail=0
tmp=$(mktemp -d)
cleanup() {
	[ -d "$tmp/ro_dir" ] && chmod 0700 "$tmp/ro_dir" 2>/dev/null || true
	rm -rf "$tmp"
}
trap cleanup EXIT

ok() { pass=$((pass+1)); }
bad() {
	echo "FAIL test/tmpdir.sh: $1"
	if [ -s "$tmp/err" ]; then sed 's/^/    /' "$tmp/err" | cut -c 1-300 | head -10; fi
	fail=$((fail+1))
}

tdir="$tmp/my pomar tmp"
mkdir -p "$tdir"
printf 'keep me\n' > "$tdir/unrelated.txt"
printf 'stay\n' > "$tdir/pomar-keep-note"

check_tdir_clean() {
	label=$1
	left=$(ls -A "$tdir" | LC_ALL=C sort | tr '\n' ' ')
	if [ "$left" = "pomar-keep-note unrelated.txt " ] &&
	   [ "$(cat "$tdir/unrelated.txt")" = "keep me" ] &&
	   [ "$(cat "$tdir/pomar-keep-note")" = "stay" ]; then
		ok
	else
		printf 'remaining files in TMPDIR: [%s]\n' "$left" > "$tmp/err"
		bad "$label"
	fi
}

mkdir -p "$tmp/proj"
printf 'fn main() { println("ok-run") }\n' > "$tmp/proj/main.pmr"
printf 'fn test_ok() { assert(1 + 1 == 2) }\n' > "$tmp/proj/ok_test.pmr"
printf 'fn test_fail() { assert(1 == 2) }\n' > "$tmp/proj/fail_test.pmr"
printf 'fn main() { unknown_sym() }\n' > "$tmp/proj/bad_compile.pmr"
printf '#link("pomar_missing_link_sym")\nextern fn pomar_missing_link_sym() -> int\nfn main() { println(#unsafe pomar_missing_link_sym()) }\n' > "$tmp/proj/bad_link.pmr"

# 1. pomar run (direct and --cc), with spaces and trailing slash in TMPDIR
if out=$(TMPDIR="$tdir" "$POMAR" run "$tmp/proj/main.pmr" --quiet 2> "$tmp/err") && [ "$out" = "ok-run" ]; then
	ok
else
	bad "pomar run with spaces in TMPDIR"
fi
check_tdir_clean "pomar run cleanup"

if out=$(TMPDIR="$tdir/" "$POMAR" run "$tmp/proj/main.pmr" --cc --quiet 2> "$tmp/err") && [ "$out" = "ok-run" ]; then
	ok
else
	bad "pomar run --cc with trailing slash in TMPDIR"
fi
check_tdir_clean "pomar run --cc cleanup"

# 2. pomar run failures (compile error and link error) clean up owned temps and preserve unrelated files
if TMPDIR="$tdir" "$POMAR" run "$tmp/proj/bad_compile.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
	bad "pomar run bad_compile unexpectedly succeeded"
else
	ok
fi
check_tdir_clean "pomar run compile failure cleanup"

if TMPDIR="$tdir" "$POMAR" run "$tmp/proj/bad_link.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
	bad "pomar run bad_link unexpectedly succeeded"
else
	ok
fi
check_tdir_clean "pomar run link failure cleanup"

# 3. pomar test (passing and failing)
if TMPDIR="$tdir" "$POMAR" test "$tmp/proj/ok_test.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
	ok
else
	bad "pomar test passing with spaces in TMPDIR"
fi
check_tdir_clean "pomar test passing cleanup"

if TMPDIR="$tdir" "$POMAR" test "$tmp/proj/fail_test.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
	bad "pomar test failing unexpectedly succeeded"
else
	ok
fi
check_tdir_clean "pomar test failing cleanup"

# 4. pomar build (default link + probe_linker/link_directly) with spaces in TMPDIR
if TMPDIR="$tdir" "$POMAR" build "$tmp/proj/main.pmr" --quiet -o "$tmp/proj/out bin" 2> "$tmp/err" &&
   [ "$("$tmp/proj/out bin")" = "ok-run" ]; then
	ok
else
	bad "pomar build with spaces in TMPDIR"
fi
check_tdir_clean "pomar build cleanup"

# 5. pomar doctor with spaces in TMPDIR (both pass and forced failure clean pomar-doctor-<pid>)
if TMPDIR="$tdir" "$POMAR" doctor > "$tmp/out" 2> "$tmp/err" && grep -q "hello from pomar" "$tmp/out"; then
	ok
else
	bad "pomar doctor with spaces in TMPDIR"
fi
check_tdir_clean "pomar doctor success cleanup"

if TMPDIR="$tdir" CC=false "$POMAR" doctor > "$tmp/out" 2> "$tmp/err"; then
	bad "pomar doctor with CC=false unexpectedly succeeded"
else
	ok
fi
check_tdir_clean "pomar doctor failure cleanup"

# 5b. Special shell characters in TMPDIR (spaces, single quote, $, parens)
odd_tdir="$tmp/Jan's \$tmp (1)"
mkdir -p "$odd_tdir"
printf 'stay\n' > "$odd_tdir/keep.txt"
if out=$(TMPDIR="$odd_tdir" "$POMAR" run "$tmp/proj/main.pmr" --cc --quiet 2> "$tmp/err") && [ "$out" = "ok-run" ] &&
   TMPDIR="$odd_tdir" "$POMAR" test "$tmp/proj/ok_test.pmr" --quiet > "$tmp/out" 2> "$tmp/err" &&
   TMPDIR="$odd_tdir" "$POMAR" doctor > "$tmp/out" 2> "$tmp/err" && grep -q "hello from pomar" "$tmp/out" &&
   TMPDIR="$odd_tdir" "$POMAR" build "$tmp/proj/main.pmr" --release --quiet -o "$tmp/proj/out odd rel" 2> "$tmp/err" &&
   [ "$("$tmp/proj/out odd rel")" = "ok-run" ] &&
   [ "$(ls -A "$odd_tdir")" = "keep.txt" ]; then
	ok
else
	bad "TMPDIR with spaces, quotes, and shell metacharacters"
fi

# 6. cache_dir() falls back to TMPDIR (not /tmp) when HOME and XDG_CACHE_HOME are unset or empty
mkdir -p "$tmp/cproj/c dir"
printf '#c_source("c dir/val.c")\n#link("c_val") extern fn c_val() -> int\nfn main() { println(#unsafe c_val()) }\n' > "$tmp/cproj/main.pmr"
printf 'long long c_val(void) { return 77; }\n' > "$tmp/cproj/c dir/val.c"
c_tdir="$tmp/cache tmp"
mkdir -p "$c_tdir"
if env -u HOME -u XDG_CACHE_HOME TMPDIR="$c_tdir" "$POMAR" build "$tmp/cproj" --quiet -o "$tmp/cproj/out" 2> "$tmp/err" &&
   [ "$("$tmp/cproj/out")" = "77" ] &&
   [ -d "$c_tdir/.cache/pomar/c" ]; then
	ok
else
	bad "cache_dir fallback to TMPDIR when HOME/XDG_CACHE_HOME unset"
fi

c_tdir2="$tmp/cache tmp empty home"
mkdir -p "$c_tdir2"
if env -u XDG_CACHE_HOME HOME="" TMPDIR="$c_tdir2" "$POMAR" build "$tmp/cproj" --quiet -o "$tmp/cproj/out2" 2> "$tmp/err" &&
   [ "$("$tmp/cproj/out2")" = "77" ] &&
   [ -d "$c_tdir2/.cache/pomar/c" ]; then
	ok
else
	bad "cache_dir fallback to TMPDIR when HOME is empty"
fi

# 7. Unset TMPDIR and empty TMPDIR="" fall back to /tmp cleanly
if out=$(env -u TMPDIR "$POMAR" run "$tmp/proj/main.pmr" --quiet 2> "$tmp/err") && [ "$out" = "ok-run" ]; then
	ok
else
	bad "unset TMPDIR fallback"
fi

if out=$(TMPDIR="" "$POMAR" run "$tmp/proj/main.pmr" --quiet 2> "$tmp/err") && [ "$out" = "ok-run" ]; then
	ok
else
	bad "empty TMPDIR fallback"
fi

# 8. Unusable explicit TMPDIR fails clearly with a diagnostic mentioning TMPDIR
printf 'not a dir\n' > "$tmp/reg_file"
mkdir -p "$tmp/ro_dir"
chmod 0500 "$tmp/ro_dir"

check_bad_tmpdir() {
	desc=$1
	bad_dir=$2
	if TMPDIR="$bad_dir" "$POMAR" run "$tmp/proj/main.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
		bad "pomar run succeeded with $desc"
	elif grep -q "TMPDIR" "$tmp/err"; then
		ok
	else
		bad "pomar run missing TMPDIR diagnostic for $desc"
	fi
	if TMPDIR="$bad_dir" "$POMAR" doctor > "$tmp/out" 2> "$tmp/err"; then
		bad "pomar doctor succeeded with $desc"
	elif grep -q "TMPDIR" "$tmp/err"; then
		ok
	else
		bad "pomar doctor missing TMPDIR diagnostic for $desc"
	fi
	if TMPDIR="$bad_dir" "$POMAR" test "$tmp/proj/ok_test.pmr" --quiet > "$tmp/out" 2> "$tmp/err"; then
		bad "pomar test succeeded with $desc"
	elif grep -q "TMPDIR" "$tmp/err"; then
		ok
	else
		bad "pomar test missing TMPDIR diagnostic for $desc"
	fi
	if env -u HOME -u XDG_CACHE_HOME TMPDIR="$bad_dir" "$POMAR" build "$tmp/cproj" --quiet -o "$tmp/cproj/bad" > "$tmp/out" 2> "$tmp/err"; then
		bad "pomar build succeeded with $desc"
	elif grep -q "TMPDIR" "$tmp/err"; then
		ok
	else
		bad "pomar build missing TMPDIR diagnostic for $desc"
	fi
}

check_bad_tmpdir "nonexistent TMPDIR" "$tmp/no such dir"
check_bad_tmpdir "regular file TMPDIR" "$tmp/reg_file"
if [ "$(id -u)" -ne 0 ]; then
	check_bad_tmpdir "read-only 0500 TMPDIR" "$tmp/ro_dir"
fi

echo "$pass passed, $fail failed"
[ $fail = 0 ]
