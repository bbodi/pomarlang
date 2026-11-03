# Blocks and loops

Iteration has one mechanism: a function with a `#block` parameter is
expanded at every call site and the block is spliced in. There are no
iterator objects, no closures, no function pointers.

## 1. `#block` parameters

```
fn each_line(f: *own File, body: #block(line: Str)) {
    loop {
        let l = read_line(f) orelse break
        body(l)
    }
}

fn sort_by(xs: *mut [T], less: #block(a: T, b: T) -> bool)
fn consume(own arr: Array(T), body: #block(own x: T))    where own T
fn drain(arr: *mut Array(T), body: #block(own x: T))  where own T
```

A `#block` parameter is a compile-time entity, not a value. It may be called
any number of times and passed to another function's `#block` parameter.
It cannot be stored, returned, compared, or passed where a value is
expected. A function with a `#block` parameter is an **inline function**:
it has no address and no runtime body of its own.

A block type's parameter is plain or `own`: `#block(own x: T)` means
each call hands the block an own value, which the block must consume on
every path. `mut` is not written in the type; a block that writes its copy
of a plain parameter marks it at the block, `{ mut x => ... }`.

## 2. Calling with a block

A block is an expression in the argument list, parameters before `=>`; a
block without parameters has no `=>`:

```
sort_by(&mut xs, { a, b => a > b })
each_line(f, { line => set count += 1 })
twice({ set count += 1 })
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
| `for i, x in arr`  | `each_indexed(arr)`  | `int`, `T`     |
| `for k, v in map`  | `each(map)`          | `K`, `V`       |
| `for b in s.as_bytes()` | `each(s.as_bytes())`, `s: Str` | `u8`; `for cp in s.chars()` the code points |
| `for i in 0..n`    | `range(0, n)`        | `int`          |

A struct or enum of your own is iterated by its `each` function, `for mut`
by `each_mut` (functions chapter, 3a): `for h, s in pool` is `each(pool)`
and `for h, mut s in &mut pool` is `each_mut(&mut pool)`. The only writable loop
is `for mut p in &mut a`: `for mut p in a` is the error `for mut needs &mut a`,
`for p in &mut a` is `write for mut p in &mut a`, and `for mut p in &a` is
`&a is read-only: write &mut a`.

`for x in arr` on an `Array(own File)` is the error `elements are own, use
&arr, &mut arr, or consume`.

## 3. The block sees its surroundings

The block is code inside the function it is written in. It reads and
writes the enclosing `let mut` bindings directly, with the usual `set`.
There is no capture and nothing to think about.

## 4. Control flow in a block

- `continue` ends this run of the block. The inline function goes on.
- `break` leaves the innermost loop inside the inline function that
  contains the `body()` call. The author of the inline function decides
  what `break` means by where `body` is called. A `#block` called outside
  any loop makes `break` the error `nothing to break`.
- `return` returns from the function the block is written in. The rest of
  the inline function is skipped.
- Labels work across the boundary: `outer: for … { for … { break outer } }`.

Ownership is checked on the expanded code, so no extra rule is needed:
`return` inside `consume(own files) { … }` is the usual `files not consumed`.

## 5. Other loops

`loop { }` runs until `break`. `while c { }` is `loop { if not c then break; … }`.
Both take labels.

## 6. Compilation

- An inline function is checked once by itself, with each `#block` as an
  opaque callable of the declared signature. Errors in the function land at
  its definition.
- Each call site is expanded: the function body is copied in, the block is
  spliced at each `body()` call, and the result is checked as part of the
  caller. This is the same per-instantiation pass as the `where` containers.
  Errors in the block land at the call site.
- The backend never sees a block, only the loop it became. No call, no
  indirect jump, no allocation.
- Expansion depth is bounded: an inline function may not call itself.

## 7. Errors

| Message                                          | Section |
|--------------------------------------------------|---------|
| `body is a #block and cannot be stored`          | 1       |
| `elements are own, use &arr, &mut arr, or consume`  | 2       |
| `nothing to break`                               | 4       |
| `unexpected =>`                                  | 2       |
| `inline function each_line calls itself`         | 6       |
