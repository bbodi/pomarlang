#!/bin/sh
# pomar audit: the trust boundaries of the fixtures under test/audit, in text and in JSON; a folder with
# skipped folders; the files of another OS; std hidden and listed; the command lines that fail.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
pass=0; fail=0
tmp=$(mktemp -d)
ok() { pass=$((pass+1)); }
bad() { echo "FAIL test/audit.sh: $1"; sed 's/^/    /' "$tmp/diff" 2> /dev/null | cut -c 1-300 | head -20; : > "$tmp/diff"; fail=$((fail+1)); }
# audit ARGS...: stdout in $tmp/out, stderr in $tmp/err, the exit code in $rc
audit() { "$POMAR" audit "$@" > "$tmp/out" 2> "$tmp/err"; rc=$?; }
# same NAME: $tmp/out is the text on stdin, and the command gave exit code 0
same() {
	cat > "$tmp/want"
	if [ "$rc" = 0 ] && diff "$tmp/want" "$tmp/out" > "$tmp/diff" 2>&1; then ok; else { echo "exit $rc"; cat "$tmp/err"; } >> "$tmp/diff"; bad "$1"; fi
}
# fails NAME CODE TEXT: the exit code, nothing on stdout, and TEXT on stderr
fails() {
	if [ "$rc" = "$2" ] && [ ! -s "$tmp/out" ] && grep -q -- "$3" "$tmp/err"; then ok; else { echo "exit $rc"; cat "$tmp/out" "$tmp/err"; } > "$tmp/diff"; bad "$1"; fi
}
# json NAME 'PYTHON': $tmp/out is valid JSON, and the expression over it (as d) holds
json() {
	if ! command -v python3 > /dev/null 2>&1; then return; fi
	if [ "$rc" = 0 ] && python3 -m json.tool "$tmp/out" > /dev/null 2> "$tmp/diff" &&
		python3 -c "import json, sys; d = json.load(open(sys.argv[1])); sys.exit(0 if ($2) else 1)" "$tmp/out" 2>> "$tmp/diff"; then ok
	else { echo "exit $rc"; cat "$tmp/out"; } >> "$tmp/diff"; bad "$1"; fi
}

# 1. a module with no boundary
audit test/audit/pure.pmr
same "a pure module lists nothing" <<'WANT'
0 findings
WANT
audit test/audit/pure.pmr --json
json "a pure module, in JSON" 'd["summary"] == {"total": 0, "extern": 0, "ffi": 0, "unsafe": 0, "alloc": 0, "c_heap": 0} and all(d[c] == [] for c in ("extern", "ffi", "unsafe", "alloc", "c_heap"))'

# 2. one of each boundary, on its line
audit test/audit/boundaries.pmr
same "every kind of boundary, with its line" <<'WANT'
extern (2)
  test/audit/boundaries.pmr:7  extern fn c_add #link("c_add")  [test/audit/boundaries]
  test/audit/boundaries.pmr:8  extern fn c_buffer  [test/audit/boundaries]

ffi (2)
  test/audit/boundaries.pmr:4  #library("m")  [test/audit/boundaries]
  test/audit/boundaries.pmr:5  #c_source("native/add.c", include = "native", define = "OFFSET=4")  [test/audit/boundaries]

unsafe (6)
  test/audit/boundaries.pmr:10  #unsafe let mut calls  [test/audit/boundaries]
  test/audit/boundaries.pmr:12  #unsafe fn poke  [test/audit/boundaries]
  test/audit/boundaries.pmr:17  #unsafe c_buffer(size)  [test/audit/boundaries]
  test/audit/boundaries.pmr:21  #unsafe set calls = calls + 1  [test/audit/boundaries]
  test/audit/boundaries.pmr:28  #unsafe poke(&mut value)  [test/audit/boundaries]
  test/audit/boundaries.pmr:36  #unsafe c_add(count() + slot)  [test/audit/boundaries]

alloc (6)
  test/audit/boundaries.pmr:8  #alloc extern fn c_buffer  [test/audit/boundaries]
  test/audit/boundaries.pmr:16  #alloc fn grab  [test/audit/boundaries]
  test/audit/boundaries.pmr:17  #alloc #unsafe c_buffer(size)  [test/audit/boundaries]
  test/audit/boundaries.pmr:25  #alloc fn main  [test/audit/boundaries]
  test/audit/boundaries.pmr:31  #alloc grab(8)  [test/audit/boundaries]
  test/audit/boundaries.pmr:32  #alloc mem::Arena.create(64 * mem::KB, name = "audit")  [test/audit/boundaries]

c_heap (1)
  test/audit/boundaries.pmr:34  net::Conn.dial  [test/audit/boundaries]

17 findings: 2 extern, 2 ffi, 6 unsafe, 6 alloc, 1 c_heap
WANT
audit test/audit/boundaries.pmr --json
json "every kind of boundary, in JSON" '
[(c, f["kind"], f["line"]) for c in ("extern", "ffi", "unsafe", "alloc", "c_heap") for f in d[c]] == [
	("extern", "extern", 7), ("extern", "extern", 8),
	("ffi", "library", 4), ("ffi", "c_source", 5),
	("unsafe", "unsafe_global", 10), ("unsafe", "unsafe_fn", 12), ("unsafe", "unsafe_expr", 17),
	("unsafe", "unsafe_set", 21), ("unsafe", "unsafe_expr", 28), ("unsafe", "unsafe_expr", 36),
	("alloc", "alloc_extern", 8), ("alloc", "alloc_fn", 16), ("alloc", "alloc_call", 17), ("alloc", "alloc_fn", 25),
	("alloc", "alloc_call", 31), ("alloc", "alloc_call", 32),
	("c_heap", "c_heap_call", 34)]
and d["summary"] == {"total": 17, "extern": 2, "ffi": 2, "unsafe": 6, "alloc": 6, "c_heap": 1}
and all(f["file"] == "test/audit/boundaries.pmr" and f["module"] == "test/audit/boundaries" for c in ("extern", "ffi", "unsafe", "alloc", "c_heap") for f in d[c])
and d["extern"][0]["detail"] == "extern fn c_add #link(\"c_add\")" and d["c_heap"][0]["detail"] == "net::Conn.dial"'

# #unsafe on the address of a global and on a mut receiver is a flag on another node: both still list
audit test/audit/marks.pmr
same "#unsafe &mut and #unsafe mut receiver" <<'WANT'
unsafe (5)
  test/audit/marks.pmr:4  #unsafe let mut counter  [test/audit/marks]
  test/audit/marks.pmr:6  #unsafe let mut table  [test/audit/marks]
  test/audit/marks.pmr:17  #unsafe mut counter.bump()  [test/audit/marks]
  test/audit/marks.pmr:18  #unsafe &mut table[1]  [test/audit/marks]
  test/audit/marks.pmr:19  #unsafe set table[0] = counter.hits  [test/audit/marks]

5 findings: 0 extern, 0 ffi, 5 unsafe, 0 alloc, 0 c_heap
WANT

# 3. a folder: every module under it in path order, the _test files too; testdata and _scratch are passed over.
#    The project's own net::Conn.dial (main.pmr:15) is not std's; secure is std/tls, and use net brings Address
audit test/audit/proj
same "a folder of modules, sorted" <<'WANT'
extern (1)
  test/audit/proj/sub/util.pmr:1  extern fn c_answer #link("c_answer")  [test/audit/proj/sub/util]

unsafe (3)
  test/audit/proj/sub/util.pmr:4  #unsafe c_answer()  [test/audit/proj/sub/util]
  test/audit/proj/sub/util_test.pmr:2  #unsafe let mut runs  [test/audit/proj/sub/util]
  test/audit/proj/sub/util_test.pmr:5  #unsafe set runs = runs + 1  [test/audit/proj/sub/util]

c_heap (3)
  test/audit/proj/bare.pmr:7  net::Address.resolve  [test/audit/proj/bare]
  test/audit/proj/main.pmr:7  tls::Roots.system  [test/audit/proj/main]
  test/audit/proj/main.pmr:11  tls::Identity  [test/audit/proj/main]

7 findings: 1 extern, 0 ffi, 3 unsafe, 0 alloc, 3 c_heap
WANT
cp "$tmp/out" "$tmp/first"
audit test/audit/proj/
if cmp -s "$tmp/first" "$tmp/out"; then ok; else diff "$tmp/first" "$tmp/out" > "$tmp/diff"; bad "the same folder twice gives the same report"; fi
audit test/audit/proj --json
json "a folder of modules, in JSON" 'd["summary"]["total"] == 7 and [f["file"] for f in d["c_heap"]] == ["test/audit/proj/bare.pmr", "test/audit/proj/main.pmr", "test/audit/proj/main.pmr"] and not any("skipped" in f["file"] for c in ("extern", "ffi", "unsafe", "alloc", "c_heap") for f in d[c])'
# one file of the project: what it imports lists with it
audit test/audit/proj/main.pmr
if [ "$rc" = 0 ] && grep -q 'proj/sub/util.pmr:1  extern fn c_answer' "$tmp/out" && ! grep -q 'bare.pmr' "$tmp/out"; then ok; else cp "$tmp/out" "$tmp/diff"; bad "a file lists the modules it imports, and no other"; fi

# 4. the files of one OS
audit test/audit/os --os linux
same "--os linux reads plat_linux.pmr" <<'WANT'
extern (1)
  test/audit/os/plat_linux.pmr:1  extern fn c_uname #link("uname")  [test/audit/os/plat]

1 finding: 1 extern, 0 ffi, 0 unsafe, 0 alloc, 0 c_heap
WANT
audit test/audit/os --os windows
same "--os windows reads plat_windows.pmr" <<'WANT'
extern (1)
  test/audit/os/plat_windows.pmr:3  extern fn c_get_version #link("GetVersion")  [test/audit/os/plat]

ffi (1)
  test/audit/os/plat_windows.pmr:1  #library("kernel32")  [test/audit/os/plat]

2 findings: 1 extern, 1 ffi, 0 unsafe, 0 alloc, 0 c_heap
WANT
audit test/audit/os/plat_windows.pmr --os linux
fails "a file of another OS" 1 "is a file for windows"
# no path: the current folder
(cd test/audit/os && "$POMAR" audit --os linux > "$tmp/out" 2> "$tmp/err"); rc=$?
same "no path audits the current folder" <<'WANT'
extern (1)
  plat_linux.pmr:1  extern fn c_uname #link("uname")  [plat]

1 finding: 1 extern, 0 ffi, 0 unsafe, 0 alloc, 0 c_heap
WANT
# std/fetch keeps its copy on the C heap only where it is not the browser's
audit test/audit/fetch.pmr --os linux
same "a native fetch request" <<'WANT'
c_heap (1)
  test/audit/fetch.pmr:5  fetch::Request.get  [test/audit/fetch]

1 finding: 0 extern, 0 ffi, 0 unsafe, 0 alloc, 1 c_heap
WANT
audit test/audit/fetch.pmr --os wasm
same "a fetch request in a browser" <<'WANT'
0 findings
WANT

# Block-local use reaches nested blocks and accepts multiple names, including import aliases.
audit test/audit/local_use.pmr --os linux
same "bare calls after a local use" <<'WANT'
c_heap (5)
  test/audit/local_use.pmr:7  fetch::Request.get  [test/audit/local_use]
  test/audit/local_use.pmr:14  fetch::Request.get  [test/audit/local_use]
  test/audit/local_use.pmr:17  net::Conn.dial  [test/audit/local_use]
  test/audit/local_use.pmr:22  tls::Roots.system  [test/audit/local_use]
  test/audit/local_use.pmr:23  tls::Identity  [test/audit/local_use]

5 findings: 0 extern, 0 ffi, 0 unsafe, 0 alloc, 5 c_heap
WANT
audit test/audit/local_use.pmr --os linux --json
json "bare calls after a local use, in JSON" 'd["summary"]["c_heap"] == 5 and
[(f["line"], f["detail"]) for f in d["c_heap"]] == [
	(7, "fetch::Request.get"), (14, "fetch::Request.get"), (17, "net::Conn.dial"),
	(22, "tls::Roots.system"), (23, "tls::Identity")]'
audit test/audit/local_use.pmr --os wasm --json
json "local use still skips browser fetch" '[f["line"] for f in d["c_heap"]] == [17, 22, 23]'

# Audit only parses, so these deliberately out-of-scope references must stay unreported.
cat > "$tmp/scope.pmr" <<'PMR'
import "std/fetch"

fn main() {
    if true {
        fetch::abort(Request.get("before"))
        use fetch
    }
    if true {
        fetch::abort(Request.get("sibling"))
    }
}
PMR
audit "$tmp/scope.pmr" --os linux
same "a local use does not reach earlier statements or sibling blocks" <<'WANT'
0 findings
WANT

# 5. std: hidden by default, listed with --include-std
audit test/audit/boundaries.pmr
if [ "$rc" = 0 ] && ! grep -q '\[std/' "$tmp/out"; then ok; else grep '\[std/' "$tmp/out" | head -5 > "$tmp/diff"; bad "std is not listed by default"; fi
audit test/audit/boundaries.pmr --include-std
if [ "$rc" = 0 ] && grep -q 'std/net.pmr:[0-9]*  extern fn c_dial #link("pmr_net_dial")  \[std/net\]' "$tmp/out" &&
	grep -q 'test/audit/boundaries.pmr:34  net::Conn.dial' "$tmp/out"; then ok; else tail -3 "$tmp/out" > "$tmp/diff"; bad "--include-std lists std/net beside the program"; fi
audit test/audit/boundaries.pmr --include-std --json
json "--include-std, in JSON" 'd["summary"]["total"] > 17 and any(f["module"] == "std/net" for f in d["extern"]) and any(f["module"] == "std/mem" for f in d["unsafe"])'
audit std/net
if [ "$rc" = 0 ] && [ "$(cat "$tmp/out")" = "0 findings" ] && grep -q -- '--include-std' "$tmp/err"; then ok; else cat "$tmp/out" "$tmp/err" > "$tmp/diff"; bad "a std module named alone says what lists it"; fi
audit std
if [ "$rc" = 0 ] && [ "$(cat "$tmp/out")" = "0 findings" ] && grep -q -- '--include-std' "$tmp/err"; then ok; else cat "$tmp/out" "$tmp/err" > "$tmp/diff"; bad "std folder says what lists it"; fi
audit std/net --include-std
if [ "$rc" = 0 ] && grep -q 'extern fn c_dial' "$tmp/out"; then ok; else tail -3 "$tmp/out" > "$tmp/diff"; bad "a std module with --include-std"; fi

# 6. the command lines that fail
"$POMAR" audit --help > "$tmp/out" 2> "$tmp/err"; rc=$?
if [ "$rc" = 0 ] && grep -q '^usage: pomar audit' "$tmp/out" && [ ! -s "$tmp/err" ]; then ok; else cat "$tmp/out" "$tmp/err" > "$tmp/diff"; bad "--help: usage on stdout, exit 0"; fi
"$POMAR" audit -h > "$tmp/out" 2> "$tmp/err"; rc=$?
if [ "$rc" = 0 ] && grep -q '^usage: pomar audit' "$tmp/out"; then ok; else bad "-h: usage on stdout, exit 0"; fi
audit --bogus;                          fails "an unknown flag" 2 "^usage: pomar audit"
audit test/audit/pure.pmr extra.pmr;    fails "a second path" 2 "^usage: pomar audit"
audit test/audit/pure.pmr --os plan9;   fails "an unknown OS" 2 "^usage: pomar audit"
audit test/audit/pure.pmr --os;         fails "--os with no name" 2 "^usage: pomar audit"
audit "$tmp/nowhere.pmr";               fails "a file that is not there" 1 "cannot read"
audit "$tmp/nowhere";                   fails "a module that is not there" 1 "cannot read"
mkdir "$tmp/empty"
audit "$tmp/empty";                     fails "a folder with no .pmr file" 1 "no .pmr file"
printf 'fn main( {\n    let = \n' > "$tmp/broken.pmr"
audit "$tmp/broken.pmr";                fails "a syntax error" 1 "broken.pmr:1:[0-9]*: error:"
mkdir "$tmp/half" && cp test/audit/pure.pmr "$tmp/half/" && cp "$tmp/broken.pmr" "$tmp/half/"
audit "$tmp/half";                      fails "a folder with one file that does not parse" 1 "broken.pmr:1:[0-9]*: error:"
printf 'import "gone"\n\nfn main() {\n}\n' > "$tmp/orphan.pmr"
audit "$tmp/orphan.pmr";                fails "an import that is not there" 1 "orphan.pmr:1:[0-9]*: error: cannot read module"
: > "$tmp/blank.pmr"
audit "$tmp/blank.pmr"
same "an empty file" <<'WANT'
0 findings
WANT
# bytes that are no program: errors and exit 1, not a crash
awk 'BEGIN { for (i = 0; i < 4000; i++) printf "%c%c{(#unsafe \"\n", 200 + i % 50, 1 + i % 31 }' > "$tmp/noise.pmr"
audit "$tmp/noise.pmr";                 fails "a file of noise" 1 "error:"

# 7. JSON for any byte: a quote and a backslash in the file's name, a control byte and bad UTF-8 in the line
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) ;; *)
	mkdir "$tmp/odd"
	printf 'extern fn c_x(s: *u8) -> int\n\nfn main() {\n    println(#unsafe c_x("a\\"b\\\\c \377\303( // text \001"))\n}\n' > "$tmp/odd/we\"ird\\name.pmr"
	(cd "$tmp" && "$POMAR" audit odd --json > "$tmp/out" 2> "$tmp/err"); rc=$?
	json "JSON escapes a path and a source line" 'd["extern"][0]["file"] == "odd/we\"ird\\name.pmr" and d["unsafe"][0]["detail"] == "#unsafe c_x(\"a\\\"b\\\\c \ufffd\ufffd( // text \u0001\")"'
	(cd "$tmp" && "$POMAR" audit odd > "$tmp/out" 2> "$tmp/err"); rc=$?
	if [ "$rc" = 0 ] && [ "$(LC_ALL=C tr -d '\040-\176\200-\377\n' < "$tmp/out" | wc -c)" -eq 0 ]; then ok; else bad "text output prints no control byte"; fi
	;;
esac

# 8. a line of 20000 marks and a call chain 20000 deep: no stack to run out of, no time to speak of
awk 'BEGIN { printf "extern fn c_x() -> int\n\nfn main() {\n    let total = #unsafe c_x()"; for (i = 1; i < 20000; i++) printf " + #unsafe c_x()"; printf "\n    let chain = total"; for (i = 0; i < 20000; i++) printf ".next()"; printf "\n}\n" }' > "$tmp/long.pmr"
audit "$tmp/long.pmr"
if [ "$rc" = 0 ] && [ "$(tail -n 1 "$tmp/out")" = "20001 findings: 1 extern, 0 ffi, 20000 unsafe, 0 alloc, 0 c_heap" ]; then ok; else tail -n 1 "$tmp/out" > "$tmp/diff"; cat "$tmp/err" >> "$tmp/diff"; bad "a long line of marks and a deep chain"; fi

# 9. std wrappers that use C's malloc without #alloc: tls::Conn.connect and http::Response.{get,post,send}
mkdir "$tmp/wrappers"
cat > "$tmp/wrappers/http.pmr" <<'PMR'
pub struct Response { status: int }
pub fn Response.get(url: Str) -> Response { return Response(status = 200) }
PMR
cat > "$tmp/wrappers/main.pmr" <<'PMR'
import "std/http" as web
import "std/tls"
import "http"

fn check(allocator: *mut mem::Allocator) {
    let _ = tls::Conn.connect(mut allocator, "example.com", 443)
    let _ = web::Response.get(mut allocator, "https://example.com")
    let _ = web::Response.post(mut allocator, "https://example.com", "text/plain", [])
    let _ = web::Response.send(mut allocator, "HEAD", "https://example.com", [], [])
    let _ = http::Response.get("local")
    use web
    let _ = Response.get(mut allocator, "https://example.com/2")
}
PMR
audit "$tmp/wrappers/main.pmr" --json
json "tls::Conn.connect and http::Response.{get,post,send} in c_heap" '
d["summary"]["c_heap"] == 5 and [(f["line"], f["detail"]) for f in d["c_heap"]] == [
	(6, "tls::Conn.connect"), (7, "http::Response.get"), (8, "http::Response.post"),
	(9, "http::Response.send"), (12, "http::Response.get")]'

# 10. a huge single-line string literal inside #unsafe truncates cleanly
awk 'BEGIN { printf "extern fn c_s(s: *u8) -> int\n\nfn main() {\n    let _ = #unsafe c_s(\""; for (i = 0; i < 100000; i++) printf "a"; printf "\")\n}\n" }' > "$tmp/huge_str.pmr"
audit "$tmp/huge_str.pmr" --json
json "huge string literal in excerpt truncates" 'd["summary"]["unsafe"] == 1 and d["unsafe"][0]["detail"].endswith("...") and len(d["unsafe"][0]["detail"]) <= 104'

rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
