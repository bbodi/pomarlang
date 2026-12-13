#!/bin/sh
# std/json against JSONTestSuite (github.com/nst/JSONTestSuite), downloaded once into build/.
# y_ files must parse, n_ files must be rejected, i_ files may go either way but must not crash.
# Every accepted file must also round trip: encode, parse again, encode to the same text.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
suite=build/JSONTestSuite
if [ ! -d "$suite/test_parsing" ]; then
	mkdir -p "$suite" &&
	curl -fsSL https://github.com/nst/JSONTestSuite/archive/refs/heads/master.tar.gz |
		tar -xz -C "$suite" --strip-components=1 || { rm -rf "$suite"; echo "skipped: cannot download JSONTestSuite"; echo "0 passed, 0 failed"; exit 0; }
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# exits 0 when the file parses and round trips, 1 when it is rejected; anything else is a bug
cat > "$tmp/main.pmr" <<'EOF'
import "std/os"
import "std/json"
#alloc fn main() {
    let mut memory_arena = #alloc mem::Arena.create(256 * mem::MB, name = "json")
    let mut memory       = mut memory_arena.allocator()
    let data  = os::read_file(&mut memory, os::args()[0]) orelse panic("cannot read the file")
    let value = json::Value.parse(&mut memory, Str.from_bytes(data)) orelse os::exit(1)
    let text  = json::encode(&mut memory, value)
    let again = json::Value.parse(&mut memory, text) orelse err { panic("round trip: the output does not parse: ", err.why) }
    if json::encode(&mut memory, again) != text then panic("round trip: the output encodes differently")
}
EOF
$POMAR build "$tmp/main.pmr" --quiet -o "$tmp/run" || exit 1
pass=0; fail=0
for f in "$suite"/test_parsing/*.json; do
	name=$(basename "$f")
	"$tmp/run" "$f" > /dev/null 2> "$tmp/err"
	code=$?
	case "$name:$code" in
		y_*:0 | n_*:1 | i_*:0 | i_*:1) pass=$((pass+1)) ;;
		y_*:1) echo "FAIL $name: rejected"; fail=$((fail+1)) ;;
		n_*:0) echo "FAIL $name: accepted"; fail=$((fail+1)) ;;
		*) echo "FAIL $name: exit $code"; sed 's/^/    /' "$tmp/err" | head -3; fail=$((fail+1)) ;;
	esac
done
echo "$pass passed, $fail failed"
[ $fail = 0 ]
