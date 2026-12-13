#!/bin/sh
# Generate the repeated declarations and arms in a private directory. test/one.sh
# uses the usual test/ok/*.out goldens and the expected diagnostics in the source.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/ok" "$tmp/err"

{
    echo 'struct Box[T] { value: T }'
    echo 'fn same[T](value: T) -> T { return value }'
    awk 'BEGIN { for (i = 0; i < 300; i++) {
        printf "struct Item%d { count: int }\n", i
        printf "fn boxed%d(item: Item%d) -> Box[Item%d] { return Box(value = same(item)) }\n", i, i, i
    } }'
    echo 'fn main() {'
    echo '    let mut total = 0'
    awk 'BEGIN { for (i = 0; i < 300; i++) {
        printf "    let again%d: Box[Item%d] = same(boxed%d(Item%d(count = %d)))\n", i, i, i, i, i
        printf "    set total += again%d.value.count\n", i
    } }'
    printf '    println(total)\n}\n'
} > "$tmp/ok/generic_many_instances.pmr"

enum_of_300() {
    echo "enum $1 {"
    awk -v prefix="$2" -v payload="${3-}" 'BEGIN { for (i = 0; i < 300; i++) printf "    %s%d%s,\n", prefix, i, payload }'
    echo '}'
}
{
    enum_of_300 Opcode Op
    enum_of_300 Wide Wide ': int'
    printf 'fn code(opcode: Opcode) -> int {\n    if opcode as Opcode.{\n'
    awk 'BEGIN { for (i = 0; i < 300; i++) printf "        Op%d => return %d\n", i, 1000+i }'
    printf '    }\n}\n'
    printf 'fn group(opcode: Opcode) -> int {\n    if opcode as Opcode.{\n'
    awk 'BEGIN { for (i = 0; i < 290; i++) {
        if (i == 270) print "        Op270, Op271, Op272 => return -1"
        if (i < 270 || i > 272) printf "        Op%d => return %d\n", i, i
    } }'
    printf '        else => return -2\n    }\n}\n'
    printf 'fn payload(wide: Wide) -> int {\n    if wide as Wide.{\n'
    awk 'BEGIN { for (i = 0; i < 300; i++) printf "        Wide%d => return wide.value + %d\n", i, i }'
    printf '    }\n}\n'
    cat <<'PMR'
fn main() {
    println(code(Opcode.Op0), " ", code(Opcode.Op255), " ", code(Opcode.Op256), " ", code(Opcode.Op299))
    let mut total = 0
    for tag in 0..300 { set total += code(Opcode(tag)) }
    println(total)
    println(group(Opcode.Op3), " ", group(Opcode.Op269), " ", group(Opcode.Op270), " ", group(Opcode.Op272),
        " ", group(Opcode.Op289), " ", group(Opcode.Op290), " ", group(Opcode.Op299))
    println(payload(Wide.Wide0(5)), " ", payload(Wide.Wide256(5)), " ", payload(Wide.Wide299(5)))
}
PMR
} > "$tmp/ok/match_300_variants.pmr"

# Group four cases under each numeric result, ten under each boolean. Two missing
# variants, a redundant else and a long list of missing variants get distinct errors.
for dir in ok err; do
    {
        enum_of_300 Big V
        echo 'fn index(big: Big) -> int {'
        if [ "$dir" = err ]; then
            echo '    return if big == { // error: if x == { } covers not every value, V280, V299 missing: list them, or write else => ...'
        else
            echo '    return if big == {'
        fi
        awk -v mode="$dir" 'BEGIN { for (i = 0; i < 300; i += 4) {
            cases = ""
            for (j = i; j < i+4; j++) {
                if (mode == "err" && (j == 280 || j == 299)) continue
                cases = cases (cases ? ", " : "") "Big.V" j
            }
            printf "        %s => %d\n", cases, i/4
        } }'
        printf '    }\n}\n'
        printf 'fn low(big: Big) -> bool {\n    return if big == {\n'
        limit=260
        [ "$dir" = ok ] || limit=300
        awk -v limit="$limit" 'BEGIN { for (i = 0; i < limit; i += 10) {
            for (j = i; j < i+10; j++) printf "%sBig.V%d", (j == i ? "        " : ", "), j
            print " => true"
        } }'
        if [ "$dir" = err ]; then
            cat <<'PMR'
        else => false // error: every variant of Big is handled: the else never runs
    }
}
fn few(big: Big) -> bool {
    return if big == { // error: V63 and 236 more missing
        Big.V0 => true
    }
}
fn main() { println(index(Big.V0), low(Big.V1), few(Big.V2)) }
PMR
        else
            cat <<'PMR'
        else => false
    }
}
fn main() {
    println(index(Big.V0), " ", index(Big.V255), " ", index(Big.V256), " ", index(Big.V299))
    println(low(Big.V259), " ", low(Big.V260), " ", low(Big.V299))
}
PMR
        fi
    } > "$tmp/$dir/value_cases_big_enum.pmr"
done

{
    printf 'fn pick(code: int) -> int {\n    return if code == {\n'
    awk 'BEGIN { for (i = 0; i < 4096; i++) printf "        %d => %d\n", i*3, i }'
    printf '        else => -1\n    }\n}\n'
    printf 'fn fall(code: int) -> int {\n    let mut found = -1\n    if code == {\n'
    awk 'BEGIN { for (i = 0; i < 2500; i++) printf "        %d => %s %d\n", i*3, (i%3 ? "set found =" : "return"), i }'
    printf '        else => set found = -2\n    }\n    return found\n}\n'
    printf 'fn value(code: int) -> ?int {\n    let found: ?int = if code == {\n'
    awk 'BEGIN { for (i = 0; i < 300; i++) printf "        %d => some(%d)\n", i*3, i }'
    printf '        else => none\n    }\n    return found\n}\n'
    cat <<'PMR'
fn main() {
    println(pick(0), " ", pick(12285), " ", pick(1), " ", pick(12288))
    println(fall(0), " ", fall(3), " ", fall(7497), " ", fall(1), " ", fall(7500))
    println(value(0) orelse -1, " ", value(897) orelse -1, " ", value(1) orelse -1, " ", value(900) orelse -1)
    let mut total = 0
    for code in 0..12288 { set total += pick(code) + fall(code) + (value(code) orelse -1) }
    println(total)
}
PMR
} > "$tmp/ok/value_cases_most.pmr"

{
    printf 'fn double_of(value: int) -> int {\n    return if value == {\n'
    awk 'BEGIN { for (i = 0; i < 4096; i++) printf "        %d => %d\n", i, i*2 }'
    cat <<'PMR'
        4096 => 8192 // error once: more than 4096 cases is not supported
        else => -1
    }
}
fn main() { println(double_of(4096)) }
PMR
} > "$tmp/err/limits_value_cases.pmr"

pass=0
fail=0
check() {
    if sh test/one.sh "$1" "$2" > "$tmp/result"; then
        pass=$((pass+1))
    else
        cat "$tmp/result"
        fail=$((fail+1))
    fi
}
for f in "$tmp"/ok/*.pmr; do
    test -f "test/ok/$(basename "$f" .pmr).out"
    check ok "$f"
    check fmt "$f"
done
for f in "$tmp"/err/*.pmr; do check err "$f"; done
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
