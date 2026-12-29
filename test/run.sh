#!/bin/sh
# Runs every test: test/ok/*.pmr must compile, run, and print their .out file;
# test/err/*.pmr must fail to compile with every "// error: text" they list.
# If test/ok/<name>.aborts exists, the program must exit nonzero, its stdout must
# match <name>.out, and every nonblank line of <name>.stderr must be in its stderr.
# Extra build flags go in <name>.flags.
# FLAGS adds build flags, RUN runs the programs: FLAGS="--target windows-x64" RUN=wine test/run.sh,
# FLAGS="--target android-x64" RUN=rt/android/adb-run.sh with an emulator running
# <name>.<os>.out replaces <name>.out on that OS. <name>.skip lists, one per line, the OSes
# and runners (wine) the test does not run on; a project directory's is DIR/skip.
cd "$(dirname "$0")/.."
unset POMAR_MEMREPORT   # golden output uses the fixture's build default
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
export POMAR FLAGS RUN
pass=0; fail=0; skip=0
tmp=$(mktemp -d)
# on Windows python3 can be a stub that only points at the Store, and the real one is named python
py=python3; python3 -c 'import sys; sys.exit(sys.version_info[0] != 3)' > /dev/null 2>&1 || py=python
# progress: on a terminal one status line, rewritten in place; each part ends with a summary line
tty=0; [ -t 1 ] && tty=1
cur=""
clr() { if [ -n "$cur" ]; then printf '\r\033[K'; cur=""; fi; }
say() { clr; echo "$@"; }
prog() { [ $tty = 1 ] || return 0; cur=$1; printf '\r\033[K%s' "$1"; }
# no terminal (a log, HQ): a line when a part starts, as the status line would not show
note() { [ $tty = 1 ] || echo "$@"; }
part=""; t0=$(date +%s)
# starts a part of the run; the previous one gets its summary line
begin() {
	done_part
	part=$1; part_p=$pass; part_f=$fail; part_t=$(date +%s); part_dt=""
	prog "$part ..."
	note "== $part ..."
}
done_part() {
	[ -n "$part" ] || return 0
	clr
	p=$((pass-part_p)); f=$((fail-part_f)); st=ok; [ $f = 0 ] || st=FAIL
	printf '%-4s %-38s %5d passed' $st "$part" $p
	[ $f = 0 ] || printf ', %d failed' $f
	printf '  %ds\n' ${part_dt:-$(($(date +%s)-part_t))}
	part=""
}
# the OS the programs are built for: the --target in FLAGS, else this machine's
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;; *android-*) tos=android ;;
	*) case $(uname -s) in Darwin) tos=macos ;; MINGW*|MSYS*|CYGWIN*) tos=windows ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
jobs=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
# the long scripts run in three lanes beside everything else, one heavy thing per lane (a wine run
# takes GBs); bg leaves the output in $tmp/bg/NAME, the status in NAME.code, the seconds in NAME.time
mkdir "$tmp/bg"
bg() {
	n=$1; shift; s=$(date +%s)
	"$@" > "$tmp/bg/$n" 2>&1
	echo $? > "$tmp/bg/$n.code"
	echo $(($(date +%s)-s)) > "$tmp/bg/$n.time"
}
{ bg abi sh test/abi.sh; } &
lanes=$!
{ bg tui sh test/tui.sh; bg float sh test/float_fmt.sh 300000; } &
lanes="$lanes $!"
{ bg wasm sh test/wasm.sh; bg web sh test/web.sh; bg webgl sh test/webgl.sh; } &
lanes="$lanes $!"
# background jobs ignore Ctrl-C here: on an interrupt the lanes go down, children first
killtree() { for c in $(pgrep -P "$1"); do killtree "$c"; done; kill "$1" 2>/dev/null; }
trap 'for l in $lanes; do killtree $l; done; rm -rf "$tmp"; exit 130' INT TERM
# waits for a background script, then takes its seconds as the part's
await() {
	while [ ! -f "$tmp/bg/$1.time" ]; do sleep 0.2; done
	part_dt=$(cat "$tmp/bg/$1.time")
}
# a script's log: its lines but the last, then the last line, "N passed, M failed", into the counts
tally() {   # log, name
	clr; sed '$d' "$1" | grep -v '^$'
	r=$(tail -n 1 "$1"); rp=${r%% passed*}; rf=${r#*, }; rf=${rf%% failed*}
	case "$rp$rf" in *[!0-9]*|"") say "FAIL $2: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+rp)); fail=$((fail+rf)) ;; esac
}
# runs the "kind path" lines of $tmp/jobs through test/one.sh on all cores; one.sh ends each with "@@ status path"
pool() {
	n=$(wc -l < "$tmp/jobs")
	xargs -P "$jobs" -L 1 sh test/one.sh < "$tmp/jobs" 2>&1 | {
		p=0; f=0; s=0; i=0
		while IFS= read -r line; do
			case "$line" in
				"@@ pass "*) p=$((p+1)) ;; "@@ skip "*) s=$((s+1)) ;; "@@ fail "*) f=$((f+1)) ;;
				*) clr; echo "$line"; continue ;;
			esac
			i=$((i+1)); prog "$part [$i/$n] ${line#@@ * }"
			[ $((i % 50)) = 0 ] && note "   $part [$i/$n]"
		done
		echo "$p $f $s" > "$tmp/counts"
	}
	read p f s < "$tmp/counts"; pass=$((pass+p)); fail=$((fail+f)); skip=$((skip+s))
}
begin "test/ok: build, run, compare"
for f in test/ok/*.pmr; do echo "ok $f"; done > "$tmp/jobs"; pool
begin "test/err: compile errors"
for f in test/err/*.pmr; do echo "err $f"; done > "$tmp/jobs"; pool
begin "#embed file size limit"
asset="$tmp/embed-size.bin"
: > "$asset"
sparse=1
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) fsutil sparse setflag "$(cygpath -w "$asset")" > /dev/null 2>&1 || sparse=0 ;; esac
if [ "$sparse" = 1 ] && dd if=/dev/null of="$asset" bs=1 count=0 seek=4294967296 2>/dev/null; then
	printf 'fn main() { println(#embed("embed-size.bin").len()) }\n' > "$tmp/embed_size.pmr"
	for size in 4294967294 4294967295 4294967296; do
		if ! dd if=/dev/null of="$asset" bs=1 count=0 seek="$size" 2>/dev/null; then
			say "FAIL creating $size-byte #embed fixture"; fail=$((fail+1)); continue
		fi
		code=0; $POMAR check "$tmp/embed_size.pmr" --quiet 2> "$tmp/embed.err" || code=$?
		if { [ "$size" = 4294967294 ] && [ "$code" = 0 ]; } ||
		   { [ "$size" != 4294967294 ] && [ "$code" = 1 ] && grep -q '#embed cannot read' "$tmp/embed.err"; }; then
			pass=$((pass+1))
		else say "FAIL #embed check of $size bytes (exit $code)"; cat "$tmp/embed.err"; fail=$((fail+1)); fi
	done
else
	note "skipped #embed size limits: cannot create a sparse 4 GiB fixture"; skip=$((skip+1))
fi
rm -f "$asset"
# A binary embed larger than a C compiler's string literal limit, with a partial final row.
$py -c 'import sys; sys.stdout.buffer.write(bytes(range(256))*256 + bytes(range(13)))' > "$tmp/large.bin"
cat > "$tmp/large_embed.pmr" <<'EOF'
let BYTES = #embed("large.bin")

fn main() {
    assert(BYTES.len() == 65549)
    for i, byte in BYTES { assert(int(byte) == i % 256) }
}
EOF
if $POMAR run "$tmp/large_embed.pmr" --cc --quiet $FLAGS; then pass=$((pass+1))
else say "FAIL large binary #embed through C"; fail=$((fail+1)); fi
begin "large generic and match cases"
sh test/large_cases.sh > "$tmp/large.out" 2>&1
tally "$tmp/large.out" test/large_cases.sh
# project directories (test/project, test/project_*): pomar build dir finds the one file with fn main
begin "test/project*: directory builds"
for d in test/project test/project_*; do [ -f "$d/expected.out" ] && echo "project $d"; done > "$tmp/jobs"; pool
# pomar test: _test files join their module, one process per test, a Go-style report. The time of a
# failure and the call chain lines are dropped, they vary; so are the run lines, one check below has them.
begin "std, vendor and editor module tests"
for dir in std vendor tools/lsp; do
    if $POMAR test "$dir" --quiet $FLAGS > "$tmp/module-tests" 2>&1; then
        tally "$tmp/module-tests" "pomar test $dir"
    else
        cat "$tmp/module-tests"; fail=$((fail+1))
    fi
done
begin "pomar test"
ptest() { $POMAR test "$@" $FLAGS 2>&1; echo "exit $?"; }
pfilter() { sed 's/  ([0-9.]*s)$//' | grep -v -e '^      at ' -e '^run   '; }
pcheck() {   # name, args, expected output (exit line included)
	name=$1; want=$2; shift 2
	if ptest "$@" | pfilter | cmp -s - "$want"; then pass=$((pass+1)); else say "FAIL pomar test: $name"; ptest "$@" | pfilter | diff "$want" - | head -20; fail=$((fail+1)); fi
}
d=test/project_test   # its testdata/ and _scratch/ hold tests that fail: a folder's run skips them
# on Windows the lib's _windows_test file joins in, and its test fails on purpose
exp=$d/expected_test.out; [ -f "$d/expected_test.$tos.out" ] && exp="$d/expected_test.$tos.out"
{ cat $exp; echo "exit 1"; } > "$tmp/t_all.out"
pcheck "the project" "$tmp/t_all.out" $d
printf 'ok    test_blank\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_run.out"
pcheck "--run" "$tmp/t_run.out" $d --run test_blank
case $POMAR in */*) abs_pomar=$(cd "$(dirname "$POMAR")" && pwd)/$(basename "$POMAR") ;; *) abs_pomar=$POMAR ;; esac
if (cd $d && "$abs_pomar" test --run test_blank $FLAGS 2>&1; echo "exit $?") | pfilter | cmp -s - "$tmp/t_run.out"; then pass=$((pass+1))
else say "FAIL pomar test: no path tests ."; fail=$((fail+1)); fi
printf '0 passed, 0 failed\nexit 0\n' > "$tmp/t_empty.out"
pcheck "empty --run skips the compiler" "$tmp/t_empty.out" $d --run no_such_test --release --cc=missing-test-cc
pcheck "empty --run across two paths" "$tmp/t_empty.out" $d/main_test.pmr $d/lib/words.pmr --run no_such_test --release --cc=missing-test-cc
if $POMAR test $d --run no_such_test --emit-c -o "$tmp/empty-tests.exe" --quiet $FLAGS > "$tmp/empty.out" &&
   [ -s "$tmp/empty-tests.exe" ] && [ -s "$tmp/empty-tests.exe.0.c" ]; then pass=$((pass+1))
else say "FAIL pomar test: empty --run with requested output"; fail=$((fail+1)); fi
printf 'run   test_blank\nok    test_blank\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_start.out"
if ptest $d --run test_blank | cmp -s - "$tmp/t_start.out"; then pass=$((pass+1)); else say "FAIL pomar test: a test's name when it starts"; ptest $d --run test_blank | diff "$tmp/t_start.out" - | head -20; fail=$((fail+1)); fi
printf 'ok    test_verbose_output\n    hello from a passing test\n1 passed, 0 failed\nexit 0\n' > "$tmp/t_v.out"
pcheck "-v" "$tmp/t_v.out" $d --run test_verbose -v
printf 'ok    test_twice\nok    test_shared_name\n2 passed, 0 failed\nexit 0\n' > "$tmp/t_main.out"
pcheck "the main module's tests, main not run" "$tmp/t_main.out" $d/main_test.pmr
printf 'ok    test_count\nok    test_blank\nok    test_shared_name\nok    test_verbose_output\nFAIL  test_assert_fails\n    before\n    %s/lib/words_test.pmr:20: panic: want 3 words\n      word_count("a b") = 2\nFAIL  test_panics\n    index 4\n    %s/lib/words_test.pmr:28: panic: index 4 out of range for length 3\nok    test_result_ok\nFAIL  test_result_err\n    error: Bad(code = -1)\n    %s/lib/words_test.pmr:35: panic: test returned an error\n5 passed, 3 failed\nexit 1\n' $d $d $d > "$tmp/t_file.out"
[ $tos = windows ] && printf 'ok    test_count\nok    test_blank\nok    test_shared_name\nok    test_verbose_output\nFAIL  test_assert_fails\n    before\n    %s/lib/words_test.pmr:20: panic: want 3 words\n      word_count("a b") = 2\nFAIL  test_panics\n    index 4\n    %s/lib/words_test.pmr:28: panic: index 4 out of range for length 3\nok    test_result_ok\nFAIL  test_result_err\n    error: Bad(code = -1)\n    %s/lib/words_test.pmr:35: panic: test returned an error\nFAIL  test_windows_only\n    %s/lib/words_windows_test.pmr:2: panic: ran the windows test file\n5 passed, 4 failed\nexit 1\n' $d $d $d $d > "$tmp/t_file.out"
pcheck "a file: its module only" "$tmp/t_file.out" $d/lib/words.pmr
# --timeout: the hung test fails with what it printed, the next still runs; 2s, as a fresh program starts slowly on macOS
dt=test/project_timeout
{ cat $dt/expected_test.out; echo "exit 1"; } > "$tmp/t_timeout.out"
pcheck "--timeout" "$tmp/t_timeout.out" $dt --timeout 2s
# a folder module (shapes/shapes.pmr): its _test files run whether the folder or one of its files is named
printf 'ok    test_area\nok    test_inner_is_imported\n2 passed, 0 failed\nexit 0\n' > "$tmp/t_folder.out"
pcheck "a folder module" "$tmp/t_folder.out" test/project_folder/shapes
pcheck "a file of a folder module" "$tmp/t_folder.out" test/project_folder/shapes/area.pmr
# a _test.pmr with no module beside it: black-box tests that see an imported module's test helpers
printf 'ok    test_double\nok    test_flow\n2 passed, 0 failed\nexit 0\n' > "$tmp/t_blackbox.out"
pcheck "a test-only module" "$tmp/t_blackbox.out" test/project_blackbox
if $POMAR check test/project_blackbox --deny-warnings --quiet 2> "$tmp/bb.err"; then pass=$((pass+1)); else say "FAIL pomar check test/project_blackbox"; cat "$tmp/bb.err"; fail=$((fail+1)); fi
# nothing imports a test-only module: pomar check loads it before the import, pomar build never
for cmd in check build; do
	if $POMAR $cmd test/err_blackbox_import --quiet -o "$tmp/bbi" 2> "$tmp/bbi.err"; then say "FAIL $cmd imported a test-only module"; fail=$((fail+1))
	elif grep -qF "flow only has a _test.pmr file and cannot be imported" "$tmp/bbi.err"; then pass=$((pass+1)); else say "FAIL $cmd test/err_blackbox_import: wrong error"; cat "$tmp/bbi.err"; fail=$((fail+1)); fi
done
# Folder and file spellings share one type, including through a symlink to their parent.
mkdir -p "$tmp/imports/lib/shape" "$tmp/imports/link_only"
cat > "$tmp/imports/lib/shape/shape.pmr" <<'EOF'
pub struct Box { pub size: int }
EOF
cat > "$tmp/imports/link_only/link_only.pmr" <<'EOF'
// The link directive is in another file of this module.
EOF
printf '#library("m")\n' > "$tmp/imports/link_only/library.pmr"
cat > "$tmp/imports/main.pmr" <<'EOF'
import "lib/shape"
import "./lib/shape/../shape/shape" as shape_file
import "link_only"
import "std/path"
import "std/time"

fn test_value() -> int { return 1 }

fn platform_value() -> int { return 2 }
fn main() {
    let box: shape::Box = shape_file::Box(size = 3)
    println(box.size)
}
EOF
cat > "$tmp/imports/main_test.pmr" <<'EOF'
use time
fn test_imports() {
    assert(path::base("a/b") == "b")
    assert(unix_nanos() > test_value())
}
EOF
printf 'pub fn value() -> int { return platform_value() }\n' > "$tmp/imports/main_windows.pmr"
# the host's loader resolves the path: Windows' _fullpath keeps a symlink's spelling, so the link is a module of its own there
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) ;; *)
	if ln -s lib "$tmp/imports/alias" 2>/dev/null; then
		cat >> "$tmp/imports/main.pmr" <<'EOF'
import "alias/shape" as linked_shape
pub fn linked_box() -> shape::Box { return linked_shape::Box(size = 4) }
EOF
	fi ;;
esac
if $POMAR check "$tmp/imports/main.pmr" --os linux --deny-warnings --quiet 2> "$tmp/imports.err"; then pass=$((pass+1))
else say "FAIL canonical imports and references in omitted files"; cat "$tmp/imports.err"; fail=$((fail+1)); fi
# normal builds ignore _test files and refuse them by name
if $POMAR build $d --quiet -o "$tmp/pt" 2> "$tmp/pt.err" && $RUN "$tmp/pt" | grep -qx "main ran: 3"; then pass=$((pass+1)); else say "FAIL a normal build of test/project_test"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
if $POMAR build $d/main_test.pmr --quiet -o "$tmp/pt" 2> "$tmp/pt.err"; then say "FAIL main_test.pmr built as a program"; fail=$((fail+1))
elif grep -qF "is a test file" "$tmp/pt.err"; then pass=$((pass+1)); else say "FAIL main_test.pmr: wrong error"; cat "$tmp/pt.err"; fail=$((fail+1)); fi
# a test_ fn with the wrong signature is an error in a test build
$POMAR test test/err_test/bad_test.pmr --list 2> "$tmp/err.txt" >/dev/null && { say "FAIL test/err_test: compiled but should not"; fail=$((fail+1)); } || {
	ok=1
	grep -o '// error: .*' test/err_test/bad_test.pmr | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do grep -qF -- "$want" "$tmp/err.txt" || { say "FAIL test/err_test: missing error: $want"; ok=0; }; done < "$tmp/want.txt"
	if grep -q test_fine "$tmp/err.txt" || grep -q test_with_error "$tmp/err.txt"; then say "FAIL test/err_test: a good test was refused"; ok=0; fi
	# a test_ fn returning a type of its file is a test, not a constructor to declare on the type
	if grep -qF "declare it on the type" "$tmp/err.txt"; then say "FAIL test/err_test: test_ fn took the constructor lint"; ok=0; fi
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
}
begin "test/stdin: big stdin, arguments"
# std/os reads all of a big stdin, past its first buffer, and sees the arguments
if $POMAR build test/stdin/big.pmr --quiet -o "$tmp/stdin" 2> "$tmp/stdin.err" &&
	awk 'BEGIN { for (i = 0; i < 200000; i++) printf "%c", 65 + (i % 26) }' | "$tmp/stdin" x y | grep -qx "200000 bytes, sum 15499928, args 2"; then pass=$((pass+1))
else say "FAIL test/stdin/big.pmr"; cat "$tmp/stdin.err"; fail=$((fail+1)); fi
# OS files: pomar check --os reads another OS's files; a file for another OS is not built by name
begin "test/project_os: per-OS files"
for os in linux macos windows wasm; do
	prog "$part --os $os"
	if $POMAR check test/project_os --os $os --quiet 2> "$tmp/os.err"; then pass=$((pass+1)); else say "FAIL test/project_os --os $os"; cat "$tmp/os.err"; fail=$((fail+1)); fi
done
# Android takes the _linux files, and an _android file replaces its _linux sibling: else kernel is declared twice
for os in linux android; do
	if $POMAR check test/project_android --os $os --quiet 2> "$tmp/os.err"; then pass=$((pass+1)); else say "FAIL test/project_android --os $os"; cat "$tmp/os.err"; fail=$((fail+1)); fi
done
other=windows; [ $tos = windows ] && other=linux
if $POMAR build test/project_os/tool_$other.pmr --quiet -o "$tmp/tool" 2> "$tmp/os.err"; then say "FAIL tool_$other.pmr built for $tos"; fail=$((fail+1))
elif grep -qF "is a file for $other" "$tmp/os.err"; then pass=$((pass+1)); else say "FAIL tool_$other.pmr: wrong error"; cat "$tmp/os.err"; fail=$((fail+1)); fi
# --shared: a library a C loader calls, which exports pomar_main and nothing else; a panic in it names its lines
begin "test/shared: --shared libraries"
if [ $tos = linux ] && [ -z "$RUN" ] && command -v cc >/dev/null && cc test/shared/loader.c -o "$tmp/loader" -ldl; then
	for mode in --release ""; do
		if $POMAR build test/shared/lib.pmr --shared $mode --quiet -o "$tmp/libshared.so" 2> "$tmp/sh.err" &&
			"$tmp/loader" "$tmp/libshared.so" | cmp -s - test/shared/expected.out &&
			[ "$(nm -D --defined-only "$tmp/libshared.so" | awk '{print $3}')" = pomar_main ] &&
			readelf -d "$tmp/libshared.so" | grep -q 'soname: \[libshared.so\]'; then pass=$((pass+1))
		else say "FAIL test/shared $mode"; cat "$tmp/sh.err"; fail=$((fail+1)); fi
	done
	# the debug library, built last
	"$tmp/loader" "$tmp/libshared.so" x > "$tmp/sh.got" 2>&1
	if [ $? = 101 ] && cmp -s "$tmp/sh.got" test/shared/expected_panic.out; then pass=$((pass+1)); else say "FAIL test/shared: the panic"; diff test/shared/expected_panic.out "$tmp/sh.got"; fail=$((fail+1)); fi
fi
# Native C and Go hosts enter a mainless library through its exported functions.
begin "test/export: C and cgo libraries"
if $POMAR check test/export/lib.pmr --quiet --deny-warnings &&
	! $POMAR build test/export/lib.pmr --quiet -o "$tmp/export_exe" 2> "$tmp/exp.err" &&
	grep -qF 'the main module has no fn main()' "$tmp/exp.err"; then pass=$((pass+1))
else say "FAIL test/export single-file check and executable entry requirement"; fail=$((fail+1)); fi
if [ "$tos" = windows ] && [ -z "$RUN" ] && command -v cl.exe >/dev/null; then
	msvc_cc=$(cygpath -m "$(command -v cl.exe)")
	pomar_cmd=$(command -v "$POMAR")
	# Only the compiler path locates the MSVC tools in this build.
	if PATH=/usr/bin "$pomar_cmd" build test/export/lib.pmr --archive "--cc=$msvc_cc" --quiet -o "$tmp/exp.lib" &&
		[ -s "$tmp/exp.lib" ]; then pass=$((pass+1))
	else say "FAIL test/export MSVC librarian beside cl.exe"; fail=$((fail+1)); fi
fi
if [ -z "$RUN" ] && { [ "$tos" = linux ] || [ "$tos" = macos ]; } && command -v cc >/dev/null; then
	run_export_driver() {
		cc test/export/driver.c "$@" -lm -lpthread -o "$tmp/exp_bin" &&
			"$tmp/exp_bin" > "$tmp/exp.got" && cmp test/export/expected.out "$tmp/exp.got"
	}
	export_symbols() {
		if [ "$tos" = macos ]; then nm -gU "$1" | awk '$NF != "__mh_dylib_header" && $NF != "___dso_handle" {sub(/^_/, "", $NF); print $NF}' | sort
		else nm -D --defined-only "$1" | awk '{print $3}' | sort; fi
	}
	so=so; [ "$tos" = macos ] && so=dylib
	printf '%s\n' add_base call_internal fill_buf vec_add > "$tmp/exp.names"
	for mode in "" --release; do
		if $POMAR build test/export/lib.pmr --archive $mode --quiet --deny-warnings -o "$tmp/libexp.a" &&
			[ "$(ar t "$tmp/libexp.a" | grep -c '^rt-.*\.o$')" = 1 ] && run_export_driver "$tmp/libexp.a"; then pass=$((pass+1))
		else say "FAIL test/export --archive $mode"; fail=$((fail+1)); fi
		if [ "$tos" = linux ]; then
			if run_export_driver -DCOUNT_INIT -Wl,--wrap=pmr_init "$tmp/libexp.a"; then pass=$((pass+1))
			else say "FAIL test/export one-time init $mode"; fail=$((fail+1)); fi
		fi
		if $POMAR build test/export/lib.pmr --shared $mode --quiet -o "$tmp/libexp.$so" &&
			export_symbols "$tmp/libexp.$so" | cmp "$tmp/exp.names" - &&
			run_export_driver "-L$tmp" -lexp "-Wl,-rpath,$tmp"; then pass=$((pass+1))
		else say "FAIL test/export --shared $mode"; fail=$((fail+1)); fi
	done

	mkdir "$tmp/expdir"
	cp test/export/lib.pmr "$tmp/expdir/"
	printf 'invalid test file\n' > "$tmp/expdir/lib_test.pmr"
	printf '#c_source("value.c")\nextern fn host_value() -> int\n#export fn from_c() -> int { return #unsafe host_value() }\n' > "$tmp/expdir/helper.pmr"
	printf 'long long host_value(void) { return 73; }\n' > "$tmp/expdir/value.c"
	printf 'extern long long from_c(void); int main(void) { return from_c() != 73; }\n' > "$tmp/dir_driver.c"
	if $POMAR build "$tmp/expdir" --archive --quiet -o "$tmp/libexp.a" &&
		run_export_driver "$tmp/libexp.a" && cc "$tmp/dir_driver.c" "$tmp/libexp.a" -lm -lpthread -o "$tmp/dir_bin" &&
		"$tmp/dir_bin"; then pass=$((pass+1))
	else say "FAIL test/export directory archive and #c_source"; fail=$((fail+1)); fi
	if $POMAR build "$tmp/expdir" --shared --quiet -o "$tmp/libexp.$so" &&
		run_export_driver "-L$tmp" -lexp "-Wl,-rpath,$tmp"; then pass=$((pass+1))
	else say "FAIL test/export directory shared library"; fail=$((fail+1)); fi
	printf '#export("add_base") fn duplicate() {}\n' > "$tmp/expdir/helper.pmr"
	if $POMAR build "$tmp/expdir" --shared --quiet -o "$tmp/libexp.$so" 2> "$tmp/exp.err" ||
		! grep -qF 'duplicate #export symbol "add_base"' "$tmp/exp.err"; then
		say "FAIL test/export duplicate across modules"; fail=$((fail+1))
	else pass=$((pass+1)); fi
	printf 'struct Point { x: int }\n' > "$tmp/empty.pmr"
	if $POMAR build "$tmp/empty.pmr" --archive --quiet -o "$tmp/empty.a" 2> "$tmp/exp.err" ||
		! grep -qF 'a library has no #export fn and no fn main()' "$tmp/exp.err"; then
		say "FAIL test/export empty library"; fail=$((fail+1))
	else pass=$((pass+1)); fi

	printf 'fn main() { println("from main") }\n' > "$tmp/with_main.pmr"
	printf 'int pomar_main(int, char **); int main(int argc, char **argv) { return pomar_main(argc, argv); }\n' > "$tmp/with_main.c"
	if $POMAR build "$tmp/with_main.pmr" --archive --quiet &&
		cc "$tmp/with_main.c" "$tmp/libwith_main.a" -lm -lpthread -o "$tmp/main_bin" &&
		[ "$("$tmp/main_bin")" = 'from main' ]; then pass=$((pass+1))
	else say "FAIL test/export archive with main"; fail=$((fail+1)); fi

	if command -v go >/dev/null; then
		mkdir "$tmp/cgo"
		cat > "$tmp/cgo/main.go" <<'EOF'
package main

/*
#cgo LDFLAGS: ${SRCDIR}/libexp.a -lm -lpthread
#include <stdint.h>
typedef struct { float x, y; } Vec2;
int64_t add_base(int64_t);
Vec2 vec_add(Vec2, Vec2);
*/
import "C"
import "fmt"

func main() {
	sum := C.vec_add(C.Vec2{x: 1.5, y: -2}, C.Vec2{x: 2.5, y: 5})
	fmt.Println(C.add_base(23), sum.x, sum.y)
}
EOF
		if $POMAR build test/export/lib.pmr --archive --quiet -o "$tmp/cgo/libexp.a" &&
			(cd "$tmp/cgo" && CGO_ENABLED=1 go run main.go) > "$tmp/go.got" &&
			printf '123 4 3\n' | cmp - "$tmp/go.got"; then pass=$((pass+1))
		else say "FAIL test/export cgo"; fail=$((fail+1)); fi
	fi
fi
# pomar check dir: the second program, the module nothing imports and the _test files are checked too
begin "test/project_check: the whole folder"
printf 'main_test.pmr:4\norphan.pmr:4\ntool.pmr:5\nwords_test.pmr:4\n' > "$tmp/pc.want"
$POMAR check test/project_check 2>&1 | grep -o '[a-z_]*\.pmr:[0-9]*' | sort > "$tmp/pc.got"
if cmp -s "$tmp/pc.got" "$tmp/pc.want"; then pass=$((pass+1)); else say "FAIL pomar check test/project_check"; diff "$tmp/pc.want" "$tmp/pc.got"; fail=$((fail+1)); fi
if $POMAR check test/project_check --deny-warnings 2> /dev/null; then say "FAIL test/project_check --deny-warnings passed"; fail=$((fail+1)); else pass=$((pass+1)); fi
# testdata/broken.pmr is neither formatted nor correct: a folder's fmt skips it, as check does above
if $POMAR fmt --check test/project_check > "$tmp/pc.fmt" 2>&1; then pass=$((pass+1)); else say "FAIL pomar fmt --check test/project_check walked into testdata"; cat "$tmp/pc.fmt"; fail=$((fail+1)); fi
# a folder with no fn main is a library
if $POMAR check test/project_folder/shapes --quiet 2> "$tmp/pc.err"; then pass=$((pass+1)); else say "FAIL pomar check of a folder with no main"; cat "$tmp/pc.err"; fail=$((fail+1)); fi
begin "test/lint: builtin declarations"
# the declarations of the builtins in std all resolve
if POMAR_RESOLVE_DECLS=1 $POMAR check test/lint/decls.pmr --quiet 2> "$tmp/lint.err"; then pass=$((pass+1)); else say "FAIL std builtin declarations"; cat "$tmp/lint.err"; fail=$((fail+1)); fi
# a call of a builtin maps to its std declaration
POMAR_DECL_MAP=1 $POMAR check test/lint/decl_map.pmr --quiet 2>&1 | grep '^test[/\\]lint' | sed 's|[^ ]*[/\\]||g; s|\.pmr:[0-9]*$|.pmr|' > "$tmp/map.got"
if cmp -s "$tmp/map.got" test/lint/decl_map.expected; then pass=$((pass+1)); else say "FAIL builtin call to declaration map"; diff test/lint/decl_map.expected "$tmp/map.got" | head; fail=$((fail+1)); fi
# for i in 0..xs.len() that only reaches xs[i]: a warning naming the element loop, and none where the index is needed
$POMAR check test/lint/index_loop.pmr --quiet 2>&1 | sed 's|^[^ ]*[/\\]||' > "$tmp/idx.got"
if cmp -s "$tmp/idx.got" test/lint/index_loop.expected; then pass=$((pass+1)); else say "FAIL index loop warning"; diff test/lint/index_loop.expected "$tmp/idx.got" | head; fail=$((fail+1)); fi
# a long #block function pasted many times: one warning at its declaration; a short one or a rare one stays quiet
$POMAR check test/lint/block_paste.pmr --quiet 2>&1 | sed 's|^[^ ]*[/\\]||' > "$tmp/paste.got"
if cmp -s "$tmp/paste.got" test/lint/block_paste.expected; then pass=$((pass+1)); else say "FAIL block paste warning"; diff test/lint/block_paste.expected "$tmp/paste.got" | head; fail=$((fail+1)); fi
# a run of guards is one warning; an import nothing names, a parameter named like an import; hints in the form that compiles;
# an operator of a pub type that is not pub; a let mut read 5 statements past its last change; a one-line orelse { one thing }
# a [N]T before a list where a []T or [N]T is already wanted; a private declaration nothing names; a parameter or a
# local nothing reads
for name in guard_run imports hint_forms private_op mut_scope orelse_braces push_loop fixed_list unused_fn unused_decl unused_param unused_local; do
	$POMAR check test/lint/$name.pmr --quiet 2>&1 | sed 's|^[^ ]*[/\\]||' > "$tmp/$name.got"
	if cmp -s "$tmp/$name.got" test/lint/$name.expected; then pass=$((pass+1)); else say "FAIL $name warnings"; diff test/lint/$name.expected "$tmp/$name.got" | head; fail=$((fail+1)); fi
done
# a declared name of one or two letters, or one ending in _: a warning that asks for a name that says something
$POMAR check test/lint/c_shapes.pmr --quiet 2>&1 | sed 's|^[^ ]*[/\\]||' > "$tmp/shapes.got"
if cmp -s "$tmp/shapes.got" test/lint/c_shapes.expected; then pass=$((pass+1)); else say "FAIL C shape warnings"; diff test/lint/c_shapes.expected "$tmp/shapes.got" | head; fail=$((fail+1)); fi
if $POMAR check test/lint/c_shapes.pmr --quiet --deny-warnings 2>/dev/null; then say "FAIL --deny-warnings passed a program with warnings"; fail=$((fail+1)); else pass=$((pass+1)); fi
POMAR_SHORT_NAMES= $POMAR check test/lint/short_name.pmr --quiet 2>&1 | sed 's|^[^ ]*[/\\]||' > "$tmp/short.got"
if cmp -s "$tmp/short.got" test/lint/short_name.expected; then pass=$((pass+1)); else say "FAIL short name warning"; diff test/lint/short_name.expected "$tmp/short.got" | head; fail=$((fail+1)); fi
# pomar api: a module's surface; and every pub name in std and vendor has a doc comment, for every OS
$POMAR api std/op > "$tmp/op.api"
for hook in add sub mul div rem neg eq cmp hash index index_mut each each_mut; do
	if grep -Fq "pub #decl fn $hook[" "$tmp/op.api"; then pass=$((pass+1)); else say "FAIL pomar api std/op lacks $hook"; fail=$((fail+1)); fi
done
for entry in core:fmt iterator:iter json:to_json json:from_json; do
	module=${entry%:*}
	hook=${entry#*:}
	if $POMAR api "std/$module" | grep -Fq "pub #decl fn $hook["; then pass=$((pass+1)); else say "FAIL pomar api std/$module lacks $hook"; fail=$((fail+1)); fi
done
# a module with a folder beside it: vendor/gl.pmr shows, vendor/raylib.pmr shows before the folder's raymath
for want in "gl:vendor/gl: " "raylib:vendor/raylib: " "raylib:vendor/raylib/raymath: "; do
	if $POMAR api "vendor/${want%%:*}" | grep -q "^${want#*:}"; then pass=$((pass+1)); else say "FAIL pomar api vendor/${want%%:*} lacks ${want#*:}"; fail=$((fail+1)); fi
done
{ $POMAR api test/lint/api_sample.pmr; $POMAR api test/lint/api_sample first; $POMAR api test/lint/api_sample hidden 2>&1; $POMAR api test/lint/api_sample Point; $POMAR api test/lint/api_sample Point.at; $POMAR api test/lint/api_sample --takes Handle; $POMAR api test/lint/api_dir Shape; $POMAR api test/lint/api_dir --takes shape::Shape; } > "$tmp/api.got"
if cmp -s test/lint/api_sample.expected "$tmp/api.got"; then pass=$((pass+1)); else say "FAIL pomar api test/lint/api_sample"; diff test/lint/api_sample.expected "$tmp/api.got" | head; fail=$((fail+1)); fi
for os in linux macos windows wasm; do
	{ $POMAR api std --os $os; $POMAR api vendor --os $os; } > "$tmp/api.$os"
	awk '/^    \(no doc\)/ { print prev } /^[^ ].*: \(no doc\)$/ { print } { prev = $0 }' "$tmp/api.$os" | sort -u > "$tmp/nodoc.got"
	if [ -s "$tmp/nodoc.got" ]; then say "FAIL pomar api: std or vendor names with no doc comment for $os"; head -20 "$tmp/nodoc.got"; fail=$((fail+1)); else pass=$((pass+1)); fi
	# and a function that calls panic or assert says when, in a panics: line
	awk '/panics: undocumented/ { print prev } { prev = $0 }' "$tmp/api.$os" | sort -u > "$tmp/nopanics.got"
	if [ -s "$tmp/nopanics.got" ]; then say "FAIL pomar api: std or vendor functions that panic without a panics: line for $os"; head -20 "$tmp/nopanics.got"; fail=$((fail+1)); else pass=$((pass+1)); fi
done
# and every mod::name a comment in std or vendor mentions still exists
if command -v $py > /dev/null; then $py -I test/doc_refs.py > "$tmp/docrefs.out" 2>&1; tally "$tmp/docrefs.out" test/doc_refs.py; fi
# the guide is the part of the docs an agent keeps in its context: it has a line limit. Detail goes to
# doc/std.md, the spec, or the doc comments pomar api shows
guide_max=1000
if [ "$(wc -l < doc/guide.md)" -le $guide_max ]; then pass=$((pass+1)); else say "FAIL doc/guide.md is over $guide_max lines ($(wc -l < doc/guide.md)): move detail to doc/std.md or the doc comments"; fail=$((fail+1)); fi
agents_max=160
if [ "$(wc -l < AGENTS.md)" -le $agents_max ]; then pass=$((pass+1)); else say "FAIL AGENTS.md is over $agents_max lines ($(wc -l < AGENTS.md)): keep it to the rules, the forms belong in doc/guide.md"; fail=$((fail+1)); fi
# a #builtin fn of std/array.pmr that takes a []T takes an Array, a view and a [N]T: the checker lists the types
# of most builtins by hand, so each one is called on all three in test/ok/array_builtin_sources.pmr
uncalled=""
for name in $(sed -n 's/^pub #builtin fn \([a-z_]*\)\[[^]]*\]([a-z_]*: \[\].*/\1/p' std/array.pmr); do
	for src in grown view fixed; do
		grep -qF "$src.$name(" test/ok/array_builtin_sources.pmr || uncalled="$uncalled $src.$name()"
	done
done
if [ -z "$uncalled" ]; then pass=$((pass+1)); else say "FAIL test/ok/array_builtin_sources.pmr does not call these []T builtins of std/array.pmr:$uncalled"; fail=$((fail+1)); fi
# pomar fmt: test/fmt/x.input formats to x.pmr, and every .pmr here formats (the result is checked
# against the input's tokens and comments) to a fixed point
begin "pomar fmt"
if echo 'pub fn example(zz: int) {}' | POMAR_SHORT_NAMES= $POMAR fmt --stdin > "$tmp/fmt.out" 2> "$tmp/fmt.err" &&
    [ "$(grep -c 'parameter zz is too short' "$tmp/fmt.err")" -le 1 ]; then pass=$((pass+1)); else say "FAIL formatter repeats an input warning or fails on valid input"; cat "$tmp/fmt.err"; fail=$((fail+1)); fi
{
	for f in test/fmt/*.input; do echo "fmtin $f"; done
	for f in $(find std examples vendor test/ok test/fmt -name '*.pmr' | sort); do echo "fmt $f"; done
} > "$tmp/jobs"; pool
# std and vendor as committed: no warnings, and already in pomar fmt's form
begin "std, vendor: --deny-warnings, fmt --check"
for d in std vendor; do
	if $POMAR check $d --deny-warnings --quiet > "$tmp/lib.err" 2>&1; then pass=$((pass+1)); else say "FAIL pomar check $d --deny-warnings"; head -20 "$tmp/lib.err"; fail=$((fail+1)); fi
	if $POMAR fmt --check $d > "$tmp/lib.fmt" 2>&1; then pass=$((pass+1)); else say "FAIL pomar fmt --check $d: run pomar fmt on"; head -20 "$tmp/lib.fmt"; fail=$((fail+1)); fi
done
# the binding generators compile, and regenerate the committed files where their inputs are here
begin "test/vendor_gen.sh: binding generators"
sh test/vendor_gen.sh > "$tmp/vgen.out" 2>&1
tally "$tmp/vgen.out" test/vendor_gen.sh
# the library starts over between checks: a second check in one process equals the first
begin "test/same_process_recheck_twice.sh: recheck in one process"
sh test/same_process_recheck_twice.sh > "$tmp/recheck.out" 2>&1
tally "$tmp/recheck.out" test/same_process_recheck_twice.sh
# pomar check --watch reruns on an edit, and on a new file an import asks for
begin "test/watch.sh: check --watch"
sh test/watch.sh > "$tmp/watch.out" 2>&1
tally "$tmp/watch.out" test/watch.sh
begin "test/audit.sh: pomar audit"
sh test/audit.sh > "$tmp/audit.out" 2>&1
tally "$tmp/audit.out" test/audit.sh
begin "test/unchecked_slice.sh: UncheckedSlice"
if sh test/unchecked_slice.sh; then
	echo "1 passed, 0 failed"
else
	echo "FAIL test/unchecked_slice.sh"
	echo "0 passed, 1 failed"
fi > "$tmp/unchecked_slice.out" 2>&1
tally "$tmp/unchecked_slice.out" test/unchecked_slice.sh
# the library on broken code: cut and damaged versions of every file load and check without a crash
begin "test/lib_fuzz.sh: broken code"
sh test/lib_fuzz.sh > "$tmp/fuzz.out" 2>&1
tally "$tmp/fuzz.out" test/lib_fuzz.sh
# the library after a check that stopped at too many errors: the next check equals a fresh process's
begin "test/lib_bail.sh: a check after a stopped one"
sh test/lib_bail.sh > "$tmp/bail.out" 2>&1
tally "$tmp/bail.out" test/lib_bail.sh
# the driver's commands: paths with spaces and shell characters, 300 #c_source files, flags past 8 KB
begin "test/driver_paths.sh: paths in the driver's commands"
sh test/driver_paths.sh > "$tmp/paths.out" 2>&1
tally "$tmp/paths.out" test/driver_paths.sh
begin "test/check_fix.sh: pomar check --fix"
sh test/check_fix.sh > "$tmp/check_fix.out" 2>&1
tally "$tmp/check_fix.out" test/check_fix.sh
begin "test/test_flags.sh: pomar test --failed and --slowest"
sh test/test_flags.sh > "$tmp/test_flags.out" 2>&1
tally "$tmp/test_flags.out" test/test_flags.sh
begin "test/tmpdir.sh: TMPDIR handling and temp cleanup"
sh test/tmpdir.sh > "$tmp/tmpdir.out" 2>&1
tally "$tmp/tmpdir.out" test/tmpdir.sh
# the language server against the language: the numbers it copies, every test program, the real binary
begin "test/lsp.sh: language server"
sh test/lsp.sh > "$tmp/lsp.out" 2>&1
tally "$tmp/lsp.out" test/lsp.sh
begin "test/effects.sh: inferred C attributes"
sh test/effects.sh > "$tmp/effects.out" 2>&1
tally "$tmp/effects.out" test/effects.sh
# a code generation thread that does not start or join fails the build, before any link
begin "test/thread_faults.sh: failed codegen threads"
if [ -z "$FLAGS$RUN" ] && [ $tos = linux ] && command -v "${CC:-cc}" >/dev/null 2>&1; then
	sh test/thread_faults.sh > "$tmp/threads.out" 2>&1
	tally "$tmp/threads.out" test/thread_faults.sh
fi
if [ -z "$FLAGS$RUN" ]; then
	begin "test/determinism.sh: reproducible code generation"
	sh test/determinism.sh > "$tmp/determinism.out" 2>&1
	tally "$tmp/determinism.out" test/determinism.sh
fi

# release builds (wrapping, truncation)
begin "test/release.sh: release builds"
sh test/release.sh > "$tmp/release.out" 2>&1
tally "$tmp/release.out" test/release.sh
if [ -z "$FLAGS$RUN" ]; then
	begin "test/memreport.sh: debug exit report modes"
	if sh test/memreport.sh; then pass=$((pass+1)); else say "FAIL test/memreport.sh"; fail=$((fail+1)); fi
fi
# --memtrace: the recorder's log of a sample program, read back
begin "test/memtrace: allocation log"
sh test/memtrace/run.sh > "$tmp/memtrace.out" 2>&1
tally "$tmp/memtrace.out" test/memtrace/run.sh
# std/json against JSONTestSuite: what must parse, what must not, and every accepted file round trips
begin "test/json_suite.sh: JSONTestSuite"
if [ -z "$FLAGS$RUN" ]; then
	sh test/json_suite.sh > "$tmp/json.out" 2>&1
	tally "$tmp/json.out" test/json_suite.sh
fi
# the library's memory: it stays level over many checks, and a program too big for it is refused
begin "test/compiler_memory.sh: the library's memory"
if [ -z "$FLAGS$RUN" ] && command -v "${CC:-cc}" >/dev/null 2>&1; then
	sh test/compiler_memory.sh > "$tmp/memory.out" 2>&1
	tally "$tmp/memory.out" test/compiler_memory.sh
fi
# the examples print what examples/expected holds; the vendor examples build, and the windowed ones draw a few frames
begin "examples: the numbered ones, vendor"
if [ -z "$FLAGS$RUN" ]; then
	sh examples/check.sh > "$tmp/examples.out" 2>&1
	tally "$tmp/examples.out" examples/check.sh
	sh examples/vendor/check.sh > "$tmp/vendor.out" 2>&1
	tally "$tmp/vendor.out" examples/vendor/check.sh
fi
# vendor/sdl3 on SDL's dummy drivers: windows, audio, both close orders, a failed open
begin "test/vendor_sdl.sh: SDL with no display"
if [ -z "$FLAGS$RUN" ] && { [ $tos = linux ] || [ $tos = windows ]; }; then
	sh test/vendor_sdl.sh > "$tmp/vsdl.out" 2>&1
	tally "$tmp/vsdl.out" test/vendor_sdl.sh
fi
# the runtime's float printing against the C library's printf: round trip, fewest digits, closest text
begin "test/float_fmt.sh: float printing"
await float
if [ "$(cat "$tmp/bg/float.code")" = 0 ] && grep -q '^ok: 0 failures' "$tmp/bg/float"; then pass=$((pass+1))
elif grep -q '^skipped' "$tmp/bg/float"; then skip=$((skip+1))
else say "FAIL test/float_fmt.sh"; tail -n 5 "$tmp/bg/float"; fail=$((fail+1)); fi
# wasm: a few programs again under node (skipped without clang and wasm-ld, or zig, or node)
begin "test/wasm.sh: wasm under node"
await wasm; tally "$tmp/bg/wasm" test/wasm.sh
# --target web: the event ring and preload under a node stand-in, and Firefox when there is one
begin "test/web.sh: --target web"
await web; tally "$tmp/bg/web" test/web.sh
# vendor/gl on a fake WebGL2 under node (skipped like wasm.sh)
begin "test/webgl.sh: vendor/gl"
await webgl; tally "$tmp/bg/webgl" test/webgl.sh
# the std/tui demos in a pty (ConPTY on windows): keys in xterm and kitty encodings, resizes, quitting
begin "test/tui.sh: tui demos in a pty"
await tui; tally "$tmp/bg/tui" test/tui.sh
# the C ABI matrix: structs by value to C, in every native build mode
begin "test/abi.sh: C ABI matrix"
await abi; tally "$tmp/bg/abi" test/abi.sh
wait
done_part
rm -rf "$tmp"
[ $skip = 0 ] || echo "skipped $skip on $tos${RUN:+ under $RUN} (their .skip files)"
echo "$pass passed, $fail failed in $(($(date +%s)-t0))s"
[ $fail = 0 ]
