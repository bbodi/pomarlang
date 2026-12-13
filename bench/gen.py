#!/usr/bin/env python3
"""Writes a large pomarlang program for the compile-speed benchmark.

usage: gen.py OUT_DIR [LINES]   (default 50000 lines)

The program is deterministic and spread over several modules, so parallel
code generation is exercised. Each unit uses a different mix of features:
structs, enums and match, generics, optionals and results, arrays, maps,
strings and fmt, fixed arrays, #block functions, explicit allocators, own types.
"""
import os, sys

out = sys.argv[1]
target = int(sys.argv[2]) if len(sys.argv) > 2 else 50000
NMOD = 10
os.makedirs(os.path.join(out, "lib"), exist_ok=True)

COMMON = '''pub struct Vec2 { pub x: f64, pub y: f64 }
pub struct Box[T] { pub item: T, pub count: int }
pub enum Shape { Circle { r: f64 }, Rect { w: f64, h: f64 }, Empty }
error DivZero
error Negative
pub error MathError = DivZero | Negative
pub own struct Handle { pub id: int }

pub fn close(h: own Handle) -> int {
    let id = h.id
    #unsafe forget(own h)
    return id
}
pub fn area(shape: Shape) -> f64 {
    return if shape as Shape.{
        Circle => (shape.r * shape.r) * 3.14159
        Rect => shape.w * shape.h
        Empty => 0.0
    }
}
pub fn first_or[T](items: *Array[T], fallback: T) -> T {
    if len(items) == 0 { return fallback }
    return items[0]
}
pub fn Box.wrap[T](x: T) -> Box[T] { return Box(item = x, count = 1) }
pub fn safe_div(a: int, b: int) -> int | MathError {
    if b == 0 { return DivZero }
    if a < 0 { return Negative }
    return a / b
}
pub fn each_even(count: int, body: #block(index: int)) {
    for i in 0..count { if (i % 2) == 0 { body(i) } }
}
'''

def unit(m, k):
    """One function group of about 60 lines; k varies the shape."""
    f = f"u{m}_{k}"
    v = k % 7
    lines = [f"pub fn {f}_a(allocator: *mut mem::Allocator, seed: int, point: *common::Vec2) -> int {{",
             "    let mut total = seed",
             "    let mut values = Array[int].with_cap(mut allocator, 16)",
             "    for i in 0..8 { mut values.push(mut allocator, (i * 3) + seed) }",
             "    for x in &values { set total += *x % 7 }",
             "    let b = common::Box.wrap(total)",
             "    let boxed = common::Box.wrap(point.x)",
             "    set total += b.count + common::first_or(&values, 0)",
             "    if boxed.item > 1.5 { set total += 1 } else { set total -= 1 }",
             f"    let r = common::safe_div(total, {v + 1}) orelse 0",
             "    set total += r",
             "    common::each_even(6, { i => set total += i })",
             "    return total",
             "}",
             f"pub fn {f}_b(allocator: *mut mem::Allocator, text: Str, count: int) -> String {{",
             "    let mut out = String.with_cap(mut allocator, 256)",
             "    let mut seen = Map[Str, int].with_cap(mut allocator, 32)",
             "    for w in split_byte(text, c' ') {",
             "        let old = seen.get(w) orelse 0",
             "        mut seen.put(mut allocator, w, old + 1)",
             "    }",
             f"    mut out.push_str(mut allocator, fmt(mut allocator, \"${{len(seen)}} words, count ${{count}}, k {k}\"))",
             "    if text.starts_with(\"a\") and (count > 2) { mut out.push_str(mut allocator, \"!\") }",
             "    return out",
             "}",
             f"pub fn {f}_c(seed: int) -> f64 {{",
             "    let mut grid = [4][4]f64(fill = [4]f64(fill = 0.0))",
             "    for i in 0..4 {",
             "        for j in 0..4 { set grid[i][j] = f64((i * j) + seed) * 0.5 }",
             "    }",
             f"    let shapes = [3]common::Shape[common::Shape.Circle(r = {v}.5), common::Shape.Rect(w = 2.0, h = {v + 1}.0), common::Shape.Empty]",
             "    let mut sum = 0.0",
             "    for shape in shapes { set sum += common::area(shape) }",
             "    for row in grid { for x in row { set sum += x } }",
             "    let maybe: ?f64 = if seed > 3 then some(sum) else none",
             "    if let found = maybe { set sum = found * 2.0 }",
             "    return sum",
             "}",
             f"pub fn {f}_d(allocator: *mut mem::Allocator, seed: int) -> int {{",
             "    let mut acc = 0",
             "    {",
             "        let mut tmp = Array[common::Vec2].with_cap(mut allocator, 32)",
             "        for i in 0..16 { mut tmp.push(mut allocator, common::Vec2(x = f64(i), y = f64(seed - i))) }",
             "        for mut point in &mut tmp { set point.x = point.x + point.y }",
             "        for point in &tmp { if point.x > 4.0 { set acc += 1 } }",
             "    }",
             "    let own h = common::Handle(id = seed)",
             "    set acc += common::close(own h)",
             "    let mut step = 0",
             "    while step < 10 {",
             "        set step += 1",
             f"        if (step % {v + 2}) == 0 {{ continue }}",
             "        set acc += step * 2",
             "    }",
             "    return acc",
             "}",
             ]
    return lines

def main_lines(nunits):
    body = ["#alloc fn main() {", "    let mut memory_arena = #alloc mem::Arena.create(1 * mem::GB, name = \"memory\")", "    let mut memory = mut memory_arena.allocator()", "    let origin = common::Vec2(x = 2.0, y = 3.0)", "    let mut total = 0", "    let mut float_total = 0.0"]
    for m in range(NMOD):
        for k in range(0, nunits, max(1, nunits // 20)):
            body.append(f"    set total += m{m}::u{m}_{k}_a(&mut memory, {k}, &origin) + m{m}::u{m}_{k}_d(&mut memory, {k})")
            body.append(f"    set float_total += m{m}::u{m}_{k}_c({k})")
            body.append(f"    println(m{m}::u{m}_{k}_b(&mut memory, \"a b c a\", {k}))")
    body += ["    println(\"total \", total, \" \", Fixed.from(float_total, 2))", "}"]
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
