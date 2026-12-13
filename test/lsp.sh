#!/bin/sh
# Keeps the language server up with the language. Prints failures, then "N passed, M failed".
#   - the numbers tools/pomarc/pomarc.pmr copies equal the compiler's
#   - completion's directives (src/lex.c) are the ones src/parse.c reads
#   - test/lsp_sweep.pmr over every test, example and std file: no crash, and no gap but the causes
#     test/lsp_sweep.known lists, each of which must still happen
#   - the words nothing declares (own_word in test/lsp_sweep.pmr) hover and go nowhere; printed, and each must still occur
#   - test/lib/members.pmr sweeps to test/lib/members.sweep: what is by design, and the gaps that must stay gaps
#   - the real pomar-lsp answers on stdin and stdout, in the protocol's framing
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
# bytes, not letters: sort and comm must agree on the order, awk must count bytes
LC_ALL=C; export LC_ALL
CC="${CC:-cc}"
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) echo "skipped: no language server tests on Windows"; echo "0 passed, 0 failed"; exit 0 ;; esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
pass=0; fail=0
ok() { pass=$((pass+1)); }
bad() { echo "FAIL $*"; fail=$((fail+1)); }

# ---- the copied numbers ----
# each "let NAME = 3" of tools/pomarc/pomarc.pmr must equal the C constant of that name, and each of its enums
# must name the members of a C enum in their order, no more, no fewer: DiagKind DIAG_, DeclKind D_, Sem SEM_, Takes TAKES_
if command -v "$CC" > /dev/null 2>&1; then
	pmr=tools/pomarc/pomarc.pmr
	{
		echo "#include \"$PWD/src/pomarc.c\""
		sed -nE 's/^(pub )?let ([A-Z_]+) *= *([0-9]+).*/\2 \3/p' $pmr | while read -r name value; do
			echo "typedef char differs_$name[$name == $value ? 1 : -1];"
		done
		for pair in DiagKind:DIAG_ DeclKind:D_ Sem:SEM_ Takes:TAKES_; do
			enum=${pair%%:*}; prefix=${pair#*:}
			# the variants in order, comments dropped; the C member is the variant in capitals
			sed 's|//.*||' $pmr | awk -v e="$enum" '$0 ~ "^pub enum " e " " { on = 1 } on { printf "%s ", $0 } on && /}/ { exit }' |
				sed -E 's/^[^{]*[{]//; s/[}].*//' | tr ',' '\n' | awk 'NF { print $1 }' > "$tmp/variants"
			[ -s "$tmp/variants" ] || continue
			i=0
			while read -r variant; do
				member=$(echo "$variant" | tr a-z A-Z); case $member in TYPEPARAM) member=TPARAM ;; esac
				echo "typedef char differs_${enum}_$variant[$prefix$member == $i ? 1 : -1];"
				i=$((i+1))
			done < "$tmp/variants"
			# no member after the last: the C enum that holds the first has as many, SEM_NONE = -1 aside
			first=$prefix$(head -n 1 "$tmp/variants" | tr a-z A-Z)
			members=$(awk '/enum [{]/ { on = 1; text = "" } on { text = text " " $0 } on && /};/ { on = 0; print text }' src/*.h |
				grep -E "(^|[^A-Z_])$first([^A-Z_]|$)" | grep -oE "(^|[^A-Z_])$prefix[A-Z]+( *= *-1)?" | grep -vc -- '-1')
			echo "typedef char count_$enum[$members == $i ? 1 : -1];"
		done
		echo "typedef char differs_SEM_NONE[SEM_NONE == -1 ? 1 : -1];"   # a token with no Sem
		# DiagCode: DCODE_NONE is none on the pomar side, so MixedOperators is DCODE_MIXED_OPERATORS, 1, and on
		sed 's|//.*||' $pmr | awk '$0 ~ "^pub enum DiagCode " { on = 1 } on { printf "%s ", $0 } on && /}/ { exit }' |
			sed -E 's/^[^{]*[{]//; s/[}].*//' | tr ',' '\n' | awk 'NF { print $1 }' > "$tmp/codes"
		i=1
		while read -r variant; do
			member=$(echo "$variant" | sed -E 's/([a-z])([A-Z])/\1_\2/g' | tr a-z A-Z)
			echo "typedef char differs_DiagCode_$variant[DCODE_$member == $i ? 1 : -1];"
			i=$((i+1))
		done < "$tmp/codes"
		members=$(awk '/enum [{]/ { on = 1; text = "" } on { text = text " " $0 } on && /}/ { on = 0; print text }' src/common.h |
			grep DCODE_NONE | grep -oE 'DCODE_[A-Z_]+' | wc -l)
		echo "typedef char count_DiagCode[$members == $i ? 1 : -1];"
	} > "$tmp/numbers.c"
	if ! grep -q differs_DiagKind_Error "$tmp/numbers.c"; then bad "test/lsp.sh found no enums in pomarc.pmr"
	elif $CC -std=c99 -D_DEFAULT_SOURCE -w -fsyntax-only -Isrc "$tmp/numbers.c" 2> "$tmp/numbers.err"; then ok
	else bad "tools/pomarc/pomarc.pmr differs from the compiler's enums:"; grep -E 'differs_|count_|error' "$tmp/numbers.err" | head; fi
else
	echo "skipped: no $CC for the numbers in pomarc.pmr"
fi

# ---- the directives ----
# #any and #builtin are for std's own declarations
sed -n '/extra_words\[\] = {/,/};/p' src/lex.c | grep -oE '"#[a-z_]+"' | sort -u > "$tmp/offered"
{ grep strcmp src/parse.c | grep -oE '"#[a-z_]+"' | grep -vxE '"#(any|builtin)"'; } | sort -u > "$tmp/parsed"
if cmp -s "$tmp/offered" "$tmp/parsed"; then ok
else bad "extra_words in src/lex.c and the directives of src/parse.c differ (< only in lex.c, > only in parse.c):"; diff "$tmp/offered" "$tmp/parsed" | grep '^[<>]'; fi

# ---- the sweep ----
if ! $POMAR build test/lsp_sweep.pmr --quiet --release -o "$tmp/sweep" 2> "$tmp/build.err"; then
	bad "test/lsp_sweep.pmr does not build"; head -20 "$tmp/build.err"
	echo "$pass passed, $fail failed"; exit 1
fi
tos=linux; [ "$(uname -s)" = Darwin ] && tos=macos
others='_(windows|wasm|linux|macos)(_test)?\.pmr$'
[ $tos = linux ] && others='_(windows|wasm|macos)(_test)?\.pmr$'
[ $tos = macos ] && others='_(windows|wasm|linux)(_test)?\.pmr$'
for f in test/ok/*.pmr test/err/*.pmr examples/*.pmr std/*.pmr std/*/*.pmr vendor/*.pmr; do
	case "$f" in *'*'*) continue ;; esac
	s="${f%.pmr}.skip"
	[ -f "$s" ] && grep -qx "$tos" "$s" && continue
	echo "$f"
done | grep -vE "$others" > "$tmp/files"
mkdir "$tmp/out"
jobs=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
to=""; for t in timeout gtimeout; do command -v $t > /dev/null && { to="$t 300"; break; }; done
# one process a file, so a crash names its file
xargs -P "$jobs" -n 1 sh -c 'f=$1; o="'"$tmp"'/out/$(echo "$f" | tr / _)"
	'"$to"' "'"$tmp"'/sweep" "$f" > "$o" 2> "$o.err" || { echo "FAIL the server crashes on $f:"; tail -n 3 "$o.err"; }' sh < "$tmp/files" > "$tmp/crashes"
cat "$tmp/crashes"
crashes=$(grep -c '^FAIL' "$tmp/crashes")
fail=$((fail+crashes)); pass=$((pass+$(wc -l < "$tmp/files")-crashes))
find "$tmp/out" -type f ! -name '*.err' -exec cat {} + > "$tmp/lines" 2>/dev/null
# no gap: the word has no declaration by design
grep -v '^no-declaration ' "$tmp/lines" > "$tmp/gaps"
grep '^no-declaration ' "$tmp/lines" | awk '{ print $2 }' | sort | uniq -c | awk '{ print $2, $1 }' > "$tmp/own"
echo "no declaration, by design: $(tr '\n' ',' < "$tmp/own" | sed 's/,$//; s/,/, /g')"
for cause in array-fill builtin-type directive-option only-os slice-field type-parameter-member; do
	if [ "$crashes" = 0 ] && ! grep -q "^$cause " "$tmp/own"; then bad "language server: no $cause word seen: is own_word in test/lsp_sweep.pmr still right?"; fi
done
awk '{ print $1, $2 }' "$tmp/gaps" | sort -u > "$tmp/seen"
grep -v '^#' test/lsp_sweep.known | awk 'NF { print $1, $2 }' | sort -u > "$tmp/known"
comm -23 "$tmp/seen" "$tmp/known" > "$tmp/new"
if [ -s "$tmp/new" ]; then
	while read -r kind cause; do
		bad "language server: $kind, cause $cause, $(awk -v k="$kind" -v c="$cause" '$1 == k && $2 == c' "$tmp/gaps" | wc -l | tr -d ' ') places, not in test/lsp_sweep.known:"
		awk -v k="$kind" -v c="$cause" '$1 == k && $2 == c { print "    " $3 ": " $4 }' "$tmp/gaps" | head -n 5 | cut -c1-160
	done < "$tmp/new"
else ok; fi
comm -13 "$tmp/seen" "$tmp/known" > "$tmp/stale"
# on a crash the gaps are incomplete: a line may look stale for no reason
if [ -s "$tmp/stale" ] && [ "$crashes" = 0 ]; then
	bad "these no longer happen: delete them from test/lsp_sweep.known"; sed 's/^/    /' "$tmp/stale"
else ok; fi

# ---- what the sweep calls by design ----
# a field that returns null stays a gap, even one called len or on a generic's value: the fixture has some on purpose
"$tmp/sweep" test/lib/members.pmr > "$tmp/members.sweep" 2>&1
if diff test/lib/members.sweep "$tmp/members.sweep" > "$tmp/members.diff"; then ok
else bad "test/lsp_sweep.pmr reads test/lib/members.pmr differently from test/lib/members.sweep:"; head -20 "$tmp/members.diff"; fi

# ---- the real server ----
if ! $POMAR build tools/lsp/lsp.pmr --quiet --release -o "$tmp/pomar-lsp" 2> "$tmp/build.err"; then
	bad "tools/lsp/lsp.pmr does not build"; head -20 "$tmp/build.err"
	echo "$pass passed, $fail failed"; exit 1
fi
msg() { printf 'Content-Length: %d\r\n\r\n%s' "${#1}" "$1"; }
uri="file://$PWD/test/lib/fixture.pmr"
# the line and column of dist2 in point.dist2, from zero
set -- $(awk '{ i = index($0, "point.dist2"); if (i) { print NR - 1, i + 5; exit } }' test/lib/fixture.pmr)
{
	msg '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"capabilities":{}}}'
	msg '{"jsonrpc":"2.0","method":"initialized","params":{}}'
	msg '{"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":"'"$uri"'"},"position":{"line":'"$1"',"character":'"$2"'}}}'
	msg '{"jsonrpc":"2.0","id":3,"method":"textDocument/completion","params":{"textDocument":{"uri":"'"$uri"'"},"position":{"line":0,"character":0}}}'
	msg '{"jsonrpc":"2.0","id":4,"method":"shutdown"}'
	msg '{"jsonrpc":"2.0","method":"exit"}'
} > "$tmp/in"
POMAR_STD="$PWD/std" "$tmp/pomar-lsp" < "$tmp/in" > "$tmp/lsp.out" 2> "$tmp/lsp.err"
code=$?
# every message: a header that gives its exact length in bytes, then the body; a body per line
awk '{ gsub(/Content-Length: /, "\n&"); print }' "$tmp/lsp.out" | tr -d '\r' | awk '
	/^Content-Length: / { n = $2 + 0; getline; getline body; if (length(body) != n) { print "header says " n ", body has " length(body) ": " substr(body, 1, 80); exit 1 } print body; }
	' > "$tmp/bodies"
framed=$?
smoke=1
[ "$code" = 0 ] || { bad "pomar-lsp exited $code"; head -5 "$tmp/lsp.err"; smoke=0; }
[ "$framed" = 0 ] || { bad "pomar-lsp framing: $(tail -n 1 "$tmp/bodies")"; smoke=0; }
for want in '"serverInfo":{"name":"pomar-lsp"' 'fn dist2(point: \*Point) -> int' '"label":"#sizeof"' '"label":"fn"' '"label":"use"' '"id":4,"result":null'; do
	grep -q -- "$want" "$tmp/bodies" || { bad "pomar-lsp: no $want in its answers"; smoke=0; }
done
[ $smoke = 1 ] && ok
# an exit with no shutdown before it is 1
msg '{"jsonrpc":"2.0","method":"exit"}' > "$tmp/in"
POMAR_STD="$PWD/std" "$tmp/pomar-lsp" < "$tmp/in" > /dev/null 2>&1
if [ $? = 1 ]; then ok; else bad "pomar-lsp: an exit with no shutdown should exit 1"; fi

# Keep the first test running until the server answers an unrelated request. A second test
# queues behind it; both IDs and their file names must survive the intervening messages.
mkdir -p "$tmp/async/build" "$tmp/async/std"
cat > "$tmp/async/build/pomar" <<'STUB'
#!/bin/sh
for _ in $(seq 1 200); do [ -f "$TEST_GATE" ] && break; sleep 0.025; done
echo "finished $2"
STUB
chmod +x "$tmp/async/build/pomar"
mkfifo "$tmp/async/in"
POMAR_STD="$tmp/async/std" TEST_GATE="$tmp/async/go" "$tmp/pomar-lsp" < "$tmp/async/in" > "$tmp/async/out" 2> "$tmp/async/err" &
async_pid=$!
exec 3>"$tmp/async/in"
msg '{"jsonrpc":"2.0","id":"one","method":"workspace/executeCommand","params":{"command":"pomar.runTest","arguments":["first"]}}' >&3
msg '{"jsonrpc":"2.0","id":"two","method":"workspace/executeCommand","params":{"command":"pomar.runTest","arguments":["second"]}}' >&3
msg '{"jsonrpc":"2.0","id":3,"method":"workspace/symbol","params":{"query":"name"}}' >&3
for _ in $(seq 1 100); do grep -q '"id":3,"result"' "$tmp/async/out" && break; sleep 0.025; done
if grep -q '"id":3,"result"' "$tmp/async/out" && ! grep -q 'finished first' "$tmp/async/out"; then ok
else bad "pomar-lsp blocked the symbol request while a test ran"; fi
touch "$tmp/async/go"
for _ in $(seq 1 200); do grep -q '"id":"two","result":null' "$tmp/async/out" && break; sleep 0.025; done
msg '{"jsonrpc":"2.0","id":4,"method":"shutdown"}' >&3
msg '{"jsonrpc":"2.0","method":"exit"}' >&3
exec 3>&-
if wait "$async_pid" && grep -q '"id":"one","result":null' "$tmp/async/out" &&
   grep -q '"id":"two","result":null' "$tmp/async/out" && grep -q 'second: finished second' "$tmp/async/out"; then ok
else bad "pomar-lsp lost a queued test"; head -5 "$tmp/async/err"; fi

# ---- windows paths ----
# the server built for windows, under wine (Z: is /): a drive URI as VS Code writes it, the file and its
# imports read from disk, std given with a drive and backslashes, and a drive URI in the answer
if ! command -v wine > /dev/null 2>&1; then echo "skipped windows paths: no wine"
elif ! command -v zig > /dev/null 2>&1; then echo "skipped windows paths: no zig"
elif ! $POMAR build tools/lsp/lsp.pmr --quiet --release --target windows-x64 -o "$tmp/pomar-lsp.exe" 2> "$tmp/build.err"; then
	bad "tools/lsp/lsp.pmr does not build for windows"; grep -v warning "$tmp/build.err" | head -5
else
	win="file:///z%3A$PWD/test/lib"
	set -- $(awk '{ i = index($0, "path::join"); if (i) { print NR - 1, i + 6; exit } }' test/lib/fixture.pmr)
	{
		msg '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"capabilities":{}}}'
		msg '{"jsonrpc":"2.0","id":2,"method":"textDocument/definition","params":{"textDocument":{"uri":"'"$win/fixture.pmr"'"},"position":{"line":'"$1"',"character":'"$2"'}}}'
		msg '{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"'"$win/proj/main.pmr"'","languageId":"pomar","version":1,"text":"import \"lib/geom\"\nfn main() { println(geom::area(&geom::Rect(w = 2, h = 3))) }\n"}}}'
		msg '{"jsonrpc":"2.0","id":3,"method":"shutdown"}'
		msg '{"jsonrpc":"2.0","method":"exit"}'
	} > "$tmp/in"
	POMAR_STD="Z:$(echo "$PWD/std" | tr / '\\')" WINEDEBUG=-all wine "$tmp/pomar-lsp.exe" < "$tmp/in" > "$tmp/win.out" 2> /dev/null
	code=$?
	winok=1
	[ "$code" = 0 ] || { bad "pomar-lsp.exe exited $code"; winok=0; }
	grep -q "\"id\":2,\"result\":{\"uri\":\"file:///Z%3A$PWD/std/path.pmr\"" "$tmp/win.out" || { bad "pomar-lsp.exe: no definition in std from a drive URI"; winok=0; }
	grep -q "\"uri\":\"file:///Z%3A$PWD/test/lib/proj/main.pmr\",\"diagnostics\":\[\]" "$tmp/win.out" || { bad "pomar-lsp.exe: an import beside a drive URI is not read"; winok=0; }
	[ $winok = 1 ] && ok
fi

echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
