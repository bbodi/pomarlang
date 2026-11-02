#!/usr/bin/env python3
"""Writes a large pomarlang program for the compile-speed benchmark.

usage: gen.py OUT_DIR [LINES]   (default 50000 lines)

The program is deterministic and spread over several modules, so parallel
code generation is exercised. Each unit uses a different mix of features:
structs, unions and match, generics, optionals and results, arrays, maps,
strings and fmt, fixed arrays, #block functions, arena blocks, own types.
"""
import os, sys

out = sys.argv[1]
target = int(sys.argv[2]) if len(sys.argv) > 2 else 50000
NMOD = 10
os.makedirs(os.path.join(out, "lib"), exist_ok=True)

COMMON = '''pub struct Vec2 { pub x: f64, pub y: f64 }
pub struct Box[T] { pub item: T, pub count: int }
pub union Shape { Circle { r: f64 }, Rect { w: f64, h: f64 }, Empty }
error DivZero
error Negative
pub error MathError = DivZero | Negative
pub own struct Handle { pub id: int }

pub fn close(own h: own Handle) -> int {
    let id = h.id
    #unsafe forget(own h)
    return id
}
pub fn area(s: Shape) -> f64 {
    return if s as Shape.{
        Circle { (s.r * s.r) * 3.14159 }
        Rect { s.w * s.h }
        Empty { 0.0 }
    }
}
pub fn first_or[T](xs: *Array(T), fallback: T) -> T {
    if len(xs) == 0 { return fallback }
    return xs[0]
}
pub fn wrap[T](x: T) -> Box(T) { return Box(item = x, count = 1) }
pub fn safe_div(a: int, b: int) -> int or MathError {
    if b == 0 { return err(DivZero) }
    if a < 0 { return err(Negative) }
    return ok(a / b)
}
pub fn each_even(n: int, body: #block(i: int)) {
    for i in 0..n { if (i % 2) == 0 { body(i) } }
}
'''

def unit(m, k):
    """One function group of about 60 lines; k varies the shape."""
    f = f"u{m}_{k}"
    v = k % 7
    lines = [f"pub fn {f}_a(n: int, p: *common::Vec2) -> int {{",
             "    let mut total = n",
             "    let mut xs = Array(int).with_cap(16)",
             "    for i in 0..8 { push(&mut xs, (i * 3) + n) }",
             "    for x in &xs { set total += *x % 7 }",
             "    let b = common::wrap(total)",
             "    let c = common::wrap(p.x)",
             "    set total += b.count + common::first_or(&xs, 0)",
             "    if c.item > 1.5 { set total += 1 } else { set total -= 1 }",
             f"    let r = common::safe_div(total, {v + 1}) orelse 0",
             "    set total += r",
             "    common::each_even(6, { i => set total += i })",
             "    return total",
             "}",
             f"pub fn {f}_b(s: Str, count: int) -> String {{",
             "    let mut out = String.with_cap(256)",
             "    let mut seen = Map(Str, int).with_cap(32)",
             "    for w in split_byte(s, c' ') {",
             "        let old = get(seen, w) orelse 0",
             "        put(&mut seen, w, old + 1)",
             "    }",
             f"    push_str(&mut out, fmt(\"{{}} words, count {{}}, k {k}\", len(seen), count))",
             "    if s.starts_with(\"a\") and (count > 2) { push_str(&mut out, \"!\") }",
             "    return out",
             "}",
             f"pub fn {f}_c(seed: int) -> f64 {{",
             "    let mut grid = [4][4]f64(fill = [4]f64(fill = 0.0))",
             "    for i in 0..4 {",
             "        for j in 0..4 { set grid[i][j] = f64((i * j) + seed) * 0.5 }",
             "    }",
             f"    let shapes = [3]common::Shape[common::Shape.Circle(r = {v}.5), common::Shape.Rect(w = 2.0, h = {v + 1}.0), common::Shape.Empty]",
             "    let mut sum = 0.0",
             "    for s in shapes { set sum += common::area(s) }",
             "    for row in grid { for x in row { set sum += x } }",
             "    let maybe: ?f64 = if seed > 3 then some(sum) else none",
             "    if let m = maybe { set sum = m * 2.0 }",
             "    return sum",
             "}",
             f"pub fn {f}_d(n: int) -> int {{",
             "    let mut acc = 0",
             "    arena {",
             "        let mut tmp = Array(common::Vec2).with_cap(32)",
             "        for i in 0..16 { push(&mut tmp, common::Vec2(x = f64(i), y = f64(n - i))) }",
             "        for mut q in &mut tmp { set q.x = q.x + q.y }",
             "        for q in &tmp { if q.x > 4.0 { set acc += 1 } }",
             "    }",
             "    let own h = common::Handle(id = n)",
             "    set acc += common::close(own h)",
             "    let mut k = 0",
             "    while k < 10 {",
             "        set k += 1",
             f"        if (k % {v + 2}) == 0 {{ continue }}",
             "        set acc += k * 2",
             "    }",
             "    return acc",
             "}",
             ]
    return lines

def main_lines(nunits):
    body = ["fn main() {", "    let p = common::Vec2(x = 2.0, y = 3.0)", "    let mut t = 0", "    let mut f = 0.0"]
    for m in range(NMOD):
        for k in range(0, nunits, max(1, nunits // 20)):
            body.append(f"    set t += m{m}::u{m}_{k}_a({k}, &p) + m{m}::u{m}_{k}_d({k})")
            body.append(f"    set f += m{m}::u{m}_{k}_c({k})")
            body.append(f"    println(\"{{}}\", m{m}::u{m}_{k}_b(\"a b c a\", {k}))")
    body += ["    println(\"total {} {.2}\", t, f)", "}"]
    return body

per_unit = len(unit(0, 0))
common_lines = COMMON.count("\n") + 1
nunits = max(1, (target - common_lines - 200) // (per_unit * NMOD))
with open(os.path.join(out, "lib", "common.pmr"), "w") as fh:
    fh.write(COMMON)
for m in range(NMOD):
    with open(os.path.join(out, "lib", f"m{m}.pmr"), "w") as fh:
        fh.write('import "lib/common"\n\n')
        for k in range(nunits):
            fh.write("\n".join(unit(m, k)) + "\n")
with open(os.path.join(out, "main.pmr"), "w") as fh:
    fh.write("".join(f'import "lib/m{m}"\n' for m in range(NMOD)))
    fh.write('import "lib/common"\n\n')
    fh.write("\n".join(main_lines(nunits)) + "\n")
