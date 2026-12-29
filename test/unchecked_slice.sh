#!/bin/sh
# Check the opt-in boundary and inspect the release code before C optimization.
set -eu
cd "$(dirname "$0")/.."
pomar=${POMAR:-./build/pomar}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

reject() {
    cat > "$tmp/bad.pmr"
    if "$pomar" check "$tmp/bad.pmr" > "$tmp/log" 2>&1 || ! grep -Fq "$1" "$tmp/log"; then
        echo "expected rejection containing $1"
        cat "$tmp/bad.pmr" "$tmp/log"
        exit 1
    fi
}

reject 'unchecked is unsafe' <<'EOF'
fn main() {
    let src = [1]int[1]
    let _ = src.unchecked()
}
EOF
reject 'unchecked is unsafe' <<'EOF'
fn main() {
    let mut dst = [1]int[1]
    let _ = mut dst.unchecked()
}
EOF
reject 'read-only' <<'EOF'
fn main() {
    let src = [1]int[1]
    let mut view = #unsafe src.unchecked()
    set view[0] = 2
}
EOF
reject 'read-only' <<'EOF'
fn main() {
    let src = [1]int[1]
    let mut view = #unsafe src.unchecked()
    let _ = &mut view[0]
}
EOF
reject 'view is not let mut' <<'EOF'
fn main() {
    let mut dst = [1]int[1]
    let view = #unsafe mut dst.unchecked()
    set view[0] = 2
}
EOF
reject 'an index must be an integer' <<'EOF'
fn main() {
    let src = [1]int[1]
    let view = #unsafe src.unchecked()
    let _ = view[true]
}
EOF
reject 'private fields (data)' <<'EOF'
fn main() { let _ = UncheckedSlice[int, ro](data = [3]) }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> UncheckedSlice[int, ro] {
    let local = [4]int[1, 2, 3, 4]
    return #unsafe local.unchecked()
}
fn main() { let _ = bad() }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> UncheckedSlice[int, mut] {
    let mut local = [1]int[1]
    return #unsafe mut local.unchecked()
}
fn main() { let _ = bad() }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> []int {
    let local = [1]int[1]
    let view = #unsafe local.unchecked()
    return view.as_slice()
}
fn main() { let _ = bad() }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> *int {
    let local = [1]int[1]
    let view = #unsafe local.unchecked()
    return &view[0]
}
fn main() { let _ = bad() }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> *mut int {
    let mut local = [1]int[1]
    let mut view = #unsafe mut local.unchecked()
    return &mut view[0]
}
fn main() { let _ = bad() }
EOF
reject 'points into a local variable' <<'EOF'
fn bad() -> *int {
    let local = [1]int[1]
    let view = #unsafe local.unchecked()
    return at(view, 0)
}
fn main() { let _ = bad() }
EOF
reject '#unsafe marks a call' <<'EOF'
fn bump(p: *mut int) { set *p += 1 }
fn main() {
    let mut local = 1
    #unsafe mut local.bump()
}
EOF
reject 'inner is unsafe' <<'EOF'
#unsafe fn inner() -> int { return 1 }
#unsafe fn add(p: *mut int, value: int) { set *p += value }
fn main() {
    let mut local = 1
    #unsafe mut local.add(inner())
}
EOF

cat > "$tmp/receivers.pmr" <<'EOF'
#unsafe let mut counter = 0
fn bump(p: *mut int) { set *p += 1 }
#unsafe fn twice(p: *mut int) { set *p *= 2 }
fn apply(p: *mut int) { #unsafe mut p.twice() }
fn unchecked(s: Str) -> int { return s.len() }
fn main() {
    #unsafe mut counter.bump()
    #unsafe mut counter.twice()
    let mut local = 3
    #unsafe mut local.twice()
    apply(&mut local)
    assert(counter == 2 and local == 12)
    assert("abc".unchecked() == 3)
    let mut refs = [1]*mut int[&mut local]
    let mut pointers = #unsafe mut refs.unchecked()
    set *pointers[0] = 8
    let first = at(pointers, 0)
    assert(*(*first) == 8)
}
EOF
"$pomar" run "$tmp/receivers.pmr"

# The same name and layout outside std/array must still use the user hooks.
cat > "$tmp/shadow.pmr" <<'EOF'
struct UncheckedSlice[plain T, m] { data: []m T }
#impl(op::index) fn lookup[plain T, m](view: *UncheckedSlice[T, m], index: int) -> *T {
    return &view.data[1 - index]
}
#impl(op::index_mut) fn update[plain T](view: *mut UncheckedSlice[T, mut], index: int) -> *mut T {
    return &mut view.data[1 - index]
}
fn main() {
    let mut nums = [2]int[1, 2]
    let mut fake = UncheckedSlice[int, mut](data = mut nums.slice(0, 2))
    set fake[0] = 9
    assert(nums[1] == 9 and fake[1] == 1)
}
EOF
"$pomar" run "$tmp/shadow.pmr"

debug_panic() {
    cat > "$tmp/debug.pmr"
    "$pomar" build "$tmp/debug.pmr" -o "$tmp/debug"
    status=0
    "$tmp/debug" > "$tmp/log" 2>&1 || status=$?
    line=$(awk '/view\[index\]/ { print NR }' "$tmp/debug.pmr")
    if [ "$status" != 101 ] || ! grep -Fq "debug.pmr:$line: panic: index $1 out of range for length 1" "$tmp/log"; then
        echo "expected debug panic, got exit $status"
        cat "$tmp/debug.pmr" "$tmp/log"
        exit 1
    fi
}

debug_panic -1 <<'EOF'
fn main() {
    let src = [1]int[1]
    let view = #unsafe src.unchecked()
    let index = -1
    println(
        view[index]
    )
}
EOF
debug_panic 1 <<'EOF'
fn main() {
    let mut dst = [1]int[1]
    let mut view = #unsafe mut dst.unchecked()
    let index = view.len()
    set view[index] = 2
}
EOF
debug_panic 1 <<'EOF'
fn main() {
    let mut dst = [1]int[1]
    let mut view = #unsafe mut dst.unchecked()
    let index = 1
    let _ = &mut view[index]
}
EOF

cat > "$tmp/hot.pmr" <<'EOF'
fn apply(src: []f32, mut dst: []mut f32) {
    let input = #unsafe src.unchecked()
    let mut output = #unsafe mut dst.unchecked()
    blur(input, &mut output, output.len())
}
fn blur(input: *UncheckedSlice[f32, ro], output: *mut UncheckedSlice[f32, mut], count: int) {
    let mut i = 0
    while i < count {
        let next = i + 1
        let total = input[i] + input[next]
        set output[i] = total
        let mut pixel = &mut output[i]
        set *pixel /= 2.0
        set i = next
    }
}
fn checked(src: []f32, index: int) -> f32 { return src[index] }
fn main() {
    let mut dst = [2]f32(fill = 0)
    apply([1.0, 3.0, 5.0], &mut dst)
    assert(checked(dst, 0) == 2.0 and dst[1] == 4.0)
}
EOF
"$pomar" fmt "$tmp/hot.pmr" > /dev/null
"$pomar" fmt --check "$tmp/hot.pmr"
"$pomar" audit "$tmp/hot.pmr" > "$tmp/audit"
grep -Fxq 'unsafe (2)' "$tmp/audit"
grep -Fq '#unsafe src.unchecked()' "$tmp/audit"
grep -Fq '#unsafe mut dst.unchecked()' "$tmp/audit"

"$pomar" run "$tmp/hot.pmr"
"$pomar" build "$tmp/hot.pmr" --release --emit-c -o "$tmp/hot"
"$tmp/hot"
awk '
    /p_hot_blur(_[0-9]+)?\(.*\) \{$/ { probe = blur = 1; next }
    probe && /rt_panic_bounds/ { print "unexpected release check", $0; bad = 1 }
    probe {
        # Only C control flow and alignment and integer constant macros are allowed.
        code = $0
        gsub(/(if|TYG_ALIGNED|UINT64_C)[[:space:]]*\(/, "", code)
        if (code ~ /[[:alpha:]_][[:alnum:]_]*[[:space:]]*\(/) {
            print "unexpected call in blur", $0; bad = 1
        }
    }
    /p_hot_checked(_[0-9]+)?\(.*\) \{$/ { control = 1 }
    control && /rt_panic_bounds\(/ { checked = 1 }
    /^}/ { probe = control = 0 }
    END {
        if (!blur) { print "missing blur"; exit 1 }
        if (!checked) { print "ordinary slice lost its bounds check"; exit 1 }
        exit bad
    }
' "$tmp"/hot.*.c
echo "unchecked slice checks passed"
