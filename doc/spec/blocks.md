# Blocks and loops

Synchronous iteration is built on `#block` parameters: a function with a `#block`
parameter is expanded at every call site and the block is spliced in. There are no
closures (callbacks use plain `*fn` pointers, and `std/iterator` builds value cursors
on top of `#block` `op::each`).

## 1. `#block` parameters

```
fn each_line(f: *File, body: #block(line: Str)) {
    loop {
        let l = read_line(f) orelse break
        body(l)
    }
}

fn sort_by[T](xs: []mut T, less: #block(a: T, b: T) -> bool)
fn consume[own T](arr: Array[T], body: #block(x: T))
fn drain[own T](arr: *mut Array[T], body: #block(x: T))
```

A `#block` parameter is a compile-time entity, not a value. It may be called
any number of times and passed to another function's `#block` parameter.
It cannot be stored, returned, compared, or passed where a value is
expected. A function with a `#block` parameter is an **inline function**:
it has no address and no runtime body of its own.

A function takes one `#block`, and it is the last parameter: `x is a #block
and must be the last parameter`. Parameters with a default come before it.

A block type's parameter is written as any parameter, its type saying
whether it is own: `#block(f: own File)` means each call hands the block an
own value, which the block must consume on every path. `mut` is not written in the type; a block that writes its copy
of a plain parameter marks it at the block, `{ mut x => ... }`.

## 2. Calling with a block

A block is an expression in the argument list, parameters before `=>`; a
block without parameters has no `=>`:

```
sort_by(&mut xs, { a, b => a > b })
each_line(f, { line => set count += 1 })
twice({ set count += 1 })
```

The block goes to the `#block` parameter wherever it stands in the call, so
it may follow named arguments with no name of its own. The same holds for a
`#block` parameter handed on by name:

```
fn column(ui: *mut Ctx, pad: f32 = 0.0, gap: f32 = 0.0, body: #block())
mut ui.column(pad = 32.0, gap = 16.0, { mut ui.text("hello") })
fn panel(ui: *mut Ctx, body: #block()) { mut ui.column(pad = 8.0, body) }
```

`for` is sugar for a call whose last parameter is a `#block`: the loop
variables are the block's parameters.

```
for line in each_line(f) { set count += 1 }
for n in each_node(&mut world) { set n.visited = false }
for f in consume(own files) { close(own f) }
```

Arrays, maps, `Str`, and ranges are builtin inline functions, so the plain
forms are the same sugar:

| Written            | Means                | Yields         |
|--------------------|----------------------|----------------|
| `for x in arr`     | `each(arr)`          | `T`, a copy, plain `T` only |
| `for x in &arr`    | `each(&arr)`         | `*T`           |
| `for mut x in &mut arr` | `each(&mut arr)` | `*mut T`; `arr` is let mut (`mut arr` for a `*mut Array`) |
| `for mut x in arr` | `each(arr)`          | `T`, a writable copy, for a `T` that holds a `*mut`; `arr` is only read (mutation chapter, 2) |
| `for i, x in arr`  | `each_indexed(arr)`  | `int`, `T`     |
| `for i, x in it.each_indexed()` | `each_indexed(it)`, `it: iterator::Iter[S, T]` | `int`, `T`; the place in what `it` yields, from 0. No short form: `for i, x in it` is an error |
| `for k, v in map`  | `each(map)`          | `K`, `V`       |
| `for b in s.as_bytes()` | `each(s.as_bytes())`, `s: Str` | `u8`; `for cp in s.chars()` the code points |
| `for i in 0..n`    | `range(0, n)`        | `int`          |

A struct or enum of your own is iterated by its `op::each` function, `for mut`
by `op::each_mut` (functions chapter, 3a): `for y, r in grid` is `op::each(grid)`
and `for y, mut r in &mut grid` is `op::each_mut(&mut grid)`. The only loop that writes
into `a` is `for mut p in &mut a`: `for p in &mut a` is `write for mut p in &mut a`, and
`for mut p in &a` is `&a is read-only: write &mut a`. `for mut x in a` over a builtin
container binds a copy to write through, and is the error `for mut needs &mut a` when
the element holds no `*mut`; over a type of your own it is that error always.

`for x in arr` on an `Array[own File]` is the error `elements are own, use
&arr, &mut arr, or consume`.

## 3. The block sees its surroundings

The block is code inside the function it is written in. It reads and
writes the enclosing `let mut` bindings directly, with the usual `set`.
There is no capture and nothing to think about.

## 4. Control flow in a block

- `continue` ends this run of the block. The inline function goes on.
- `break` leaves the `for`: the whole call the block was passed to, the
  rest of the inline function included. A block written at a call is the
  same: `twice({ … break })` leaves `twice`. A call that `break` would
  leave without its value cannot be broken out of: `cannot break out of
  first: it returns a value`; nor can `sort_by`'s comparator.
- `return` returns from the function the block is written in. The rest of
  the inline function is skipped.
- Labels work across the boundary: `outer: for … { for … { break outer } }`.

Ownership is checked on the expanded code, so no extra rule is needed:
`return` inside `consume(own files) { … }` is the usual `files not consumed`.

## 5. Other loops

`loop { }` runs until `break`. `while c { }` is `loop { if not c then break; … }`.
An `if` statement written with `then` is only for leaving: each arm returns,
breaks, continues or panics. An `if` that does anything else takes blocks, or is a value.
Both take labels.

## 6. Compilation

- An inline function is checked once by itself, with each `#block` as an
  opaque callable of the declared signature. Errors in the function land at
  its definition.
- Each call site is expanded: the function body is copied in, the block is
  spliced at each `body()` call, and the result is checked as part of the
  caller. This is the same per-instantiation pass that checks a generic function.
  Errors in the block land at the call site.
- The backend never sees a block, only the loop it became. No call, no
  indirect jump, no allocation.
- Expansion depth is bounded: an inline function may not call itself.
- Every copy costs the C compiler: a body pasted into another inline function
  is pasted again wherever that one goes. When an inline function's body
  ends up in the program 8 times or more, at 250 AST nodes or more each and
  8000 or more in all, the checker warns once at its declaration:
  `run is expanded 27 times, about 409 nodes each: move what does not call
  view into an ordinary function`. A short helper (`row`, `each`) is never
  warned about, however often it is used. The count also takes copies in
  functions the build later drops as unused.

## 7. Block expressions

A block where a value goes, not handed to a `#block` parameter, runs on the
spot and its last expression is its value. A `mut` the value is built with
ends with the block:

```
let bg = {
    let mut c = mix(col.bg, col.bg_hover, st.hover)
    if r.pressed {
        set c = col.bg_press
    }
    c
}
```

- It takes no parameters: `{ x => ... }` is only a `#block` argument.
- `return`, `break` and `continue` in it leave the enclosing function or
  loop, as in an `if` arm. A block that ends in a statement has no value.
- In a call, a block goes to the `#block` parameter when there is one; it is
  a value only for a function without one.

## 8. Errors

| Message                                          | Section |
|--------------------------------------------------|---------|
| `body is a #block and cannot be stored`          | 1       |
| `elements are own, use &arr, &mut arr, or consume`  | 2       |
| `cannot break out of first: it returns a value`  | 4       |
| `unexpected =>`                                  | 2       |
| `inline function each_line calls itself`         | 6       |
| `a block with parameters is only an argument to a #block parameter` | 7 |

A hook declaration may take `body: #block(...)`. The implementation supplies the parameter list. For `op::each`, that list determines the number and types of the loop variables.
