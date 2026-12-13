# Ownership

This chapter defines own types, what it means to consume a value, and the
rules the checker enforces. Pointer syntax (`*T`, `*mut T`) is used as
defined in the mutation chapter and may still change; the ownership rules
do not depend on it.

## 1. Own and plain types

Every type is either **own** or **plain**.

- A plain value may be copied and dropped freely.
- An own value may be neither copied nor dropped. It must be **consumed**
  exactly once on every control-flow path from the point it comes into
  existence.

Own-ness is decided by the type alone:

| Type                            | Own?                              |
|---------------------------------|-----------------------------------|
| `int`, `f64`, `bool`, `Str`     | plain                             |
| `*T`, `*mut T`                  | plain                             |
| `struct`                        | plain                             |
| `own struct`                    | own                               |
| `enum`                         | own if any variant is own         |
| `?T`                            | own if `T` is own                 |
| `String`                        | plain                             |
| `Array[T]`                      | own if `T` is own                 |
| `Map[K, V]`                     | own if `V` is own, keys are plain |

Memory is not a resource here: containers are freed by their arena (memory
chapter). A container is own only because of what it holds.

A type declared `own struct`, `own enum` or `own error` is written `own T`
in a field, type argument, value parameter, result or `let` annotation. A pointer
borrows the value and is written `*File` or `*mut File`. Only such a type carries the prefix. A container
is own by what it holds, so it is `Array[own File]` and `Map[Str, own File]`,
not `own Array[...]`; a type parameter may turn out plain, so it is `T`;
a `T | E` is own by its parts, `own File | IoError`. The prefix is checked both ways:
`File` alone is `File is own, write own File`, and `own int` is `int is
plain, write int`. So the reason a value is own is on the line that names
its type, and `own` on a binding, a parameter or a hand-over (section 2)
marks what happens to it.

```
own struct Server { conns: Array[own Conn], log: own File, hits: int }
fn close(f: own File)
fn open(p: Str) -> own File | IoError
fn count(fs: *Array[own File]) -> int
let own m = Map[Str, own os::File].with_cap(mut allocator, 4)
```

A binding of an own type says so at its name: `let own f = open(p)`. Plain
`let f = open(p)` is the error `File is own, write let own f`, and `let own`
of a plain type is the error `int is plain: write let n or let mut n`. An own
binding is writable, like an own parameter, so there is no `let own mut`. In
a generic function `let own` is allowed for a `T` that turns out plain, so one
body serves both kinds. Pattern bindings (`if let`, `for`, block parameters)
are unchanged: their `own` is on the value or in the declaration.

A `struct` that has a field of an own type must be declared `own struct`.
Otherwise the compiler reports `own field in plain struct`. This keeps every
own type greppable by the word `own`.

```
own struct File { fd: int }
own struct Server { conns: Array[own Conn], log: own File, hits: int }
struct Point { x: int, y: int }
```

An instance of a generic struct is the exception: it is own exactly when
one of its fields is, so `struct Box[T] { elems: Array[T], ... }` is plain
for `Box[int]` and own for `Box[own Conn]`, with no `own` on the declaration.

## 2. Consuming

A value is consumed by exactly these actions:

1. Passing it by value to a function. The call site must mark it:
   `close(own f)`. A dot-call marks its receiver the same way: `own f.close()`
   is `close(own f)`, and so is `(own f).close()`; a generic `x: T` takes it
   when `T` is own. When the function only borrows its receiver the mark is
   the result's: `push(&mut arr, mut allocator, own p.make())`.
2. Moving it into a binding, a field, or a container:
   `let own g = own f`, `set p.name = own s`, `Server(name = own s, …)`,
   `push(&mut arr, mut allocator, own x)`.
3. Returning it: `return f`. No marker, returning always transfers ownership.
4. Matching it by `own` (section 6).
5. For a composite: consuming every own part of it (section 4).
6. By being handed to a `#block` parameter of an own type, which runs the
   block once per value (section 7).

The marker `own` is required at the call site when the argument's type is own,
for a binding, a field or a temporary; a plain value is copied, so it needs none. A
parameter carries no marker: its type says whether it is consumed, `f: own File`,
or copied, `b: Band`, and a copy is writable in the callee when declared `mut`
(mutation chapter, section 2). A missing marker is an error that names the fix:
`File is own, write own f`, or `close takes f by own, write close(own ...)` for a
temporary. A temporary given to the first parameter `x: T` of a function
returning `T` needs no mark: it comes back as the result (mutation chapter,
section 2). The rule is the same for builtins such as `push` and for a generic
`x: T`: the mark follows the type `T` turns out to be. A generic `x: own T`
takes own types only: `generic(1)` is the error `int is plain: own T takes own
types only`.

Returned values of an own type belong to the caller: a result type `own File`
names the type, nothing more, since returning always transfers.

## 3. Paths

The checker does not track variables, it tracks **paths**. A path is a local
binding of an own type, or an own field reachable from one through field
access only:

```
p          Server
p.conns    Array[own Conn]
p.log      own File
```

`p.hits` is plain, so it is not a path. The set of paths of a function is a
finite tree, known from the types alone before the body is checked.

Paths never go through an index or a pointer. `arr[i]`, `*ptr`, `r.field`
where `r: *mut T`, are not paths and cannot be consumed. Use `pop`,
`swap_remove`, `replace`, or a drain instead.

## 4. Rules

Each path is in state **live** or **consumed**.

1. **Consuming a path** moves it to consumed, together with every path below
   it. Consuming the last live child of a composite moves the parent to
   consumed as well.
2. **Use after consume** is an error: reading, borrowing, or consuming a path
   that is consumed, or that has any consumed path below it. Sibling paths are
   unaffected: after `p.conns` is consumed, `p.log` is usable, `p` is not.
3. **Assignment** `set path = value` requires the path to be consumed; the
   value then makes it live. Assigning over a live own path is an error,
   because the old value would be dropped.
4. **Scope exit.** At the end of a block, and at every `return`, `break`, and
   `continue` that leaves it, every path rooted in that block must be
   consumed. The error names the first live path.
5. **Join.** After `if`/`else`, `if ... as { }`, and every other branch point,
   each path must be in the same state in every branch that reaches the join.
   Branches that end in `return`, `break`, `continue`, or a call returning
   `Never` do not reach it. The error points at the branch that differs.
6. **Loops.** The state at the end of the loop body must equal the state at
   loop entry, for every path declared outside the loop. A body may consume
   an outer path only if it assigns it again before the body ends.
7. **Parameters.** A parameter of an own type belongs to the callee and is
   writable, and it is a path rooted in the function body: the callee must
   consume it. A `*T` or `*mut T` parameter
   is not a path: nothing behind it can be consumed. To take an own value out
   through `*mut`, use `mem::replace(&mut r.field, own new) -> old` or
   `take_value(&mut r.maybe) -> ?T`.
8. **A leaf own value ends with `forget`.** A type like `own struct File {
   fd: int }` has no own parts to consume, so the function that releases the
   resource ends with `#unsafe forget(own f)` after the extern call that
   closes it:

   ```
   fn close(f: own File) {
       #unsafe c_close(f.fd)
       #unsafe forget(own f)
   }
   ```
9. **No implicit drop anywhere.** Not at scope end, not on reassignment, not
   on panic. The only escape hatch is `#unsafe forget(own x)`, which
   marks the path consumed and does nothing. It exists for FFI and is
   greppable.

## 5. Containers

Containers are plain unless their elements are own. The element type decides
which operations exist: `[plain T]` takes an element that can be copied, `[own T]`
one that must be consumed, `[T]` either.

```
fn push[T](arr: *mut Array[T], allocator: *mut mem::Allocator, x: T)   // both kinds
fn pop[T](arr: *mut Array[T]) -> ?T                                    // both kinds, caller owns the result
fn swap_remove[T](arr: *mut Array[T], i: int) -> T                     // both kinds
fn len[T](arr: []T) -> int                                             // both kinds
fn get[plain T](arr: []T, i: int) -> T                                 // copy out
fn clear[plain T](arr: *mut Array[T])
fn consume[own T](arr: Array[T], body: #block(x: T))                   // consume, see section 7
fn drain[own T](arr: *mut Array[T], body: #block(x: T))                // empty it, keep using it
fn free[plain T](arr: Array[T], allocator: *mut mem::Allocator)        // the buffer goes back
fn free[own T](arr: Array[T], allocator: *mut mem::Allocator, body: #block(x: T)) // every element handed out, then the buffer
```

Two declarations with mutually exclusive constraints are one function
with two cases, not an overload: the two `#builtin fn free` in `std/array.pmr`.
std declares `get`, `clear`, `consume` and `drain` with a bare `[T]` and the checker
applies the constraint itself, so that when no case matches, the error says which
operation to use instead: `no get for Array[own File]: elements are own, use &a[i] or
pop`. `&arr[i]` and `&mut arr[i]` point at an element of either kind where it is. `consume` on a plain container is the error `Array[int] is plain, nothing
to consume`: its memory belongs to the arena. `len` is a builtin, so it also counts an `Array` of own
elements, which has no `[]T`: `conns.len()` does not consume it.

`Map[K, V]` follows the same pattern. Keys must be plain.

Reading the elements of an `Array[T]`, a `[N]T` or a `Slice[T]` of plain elements is `[]T` (memory chapter,
section 6), which a plain container converts to by itself. Own elements have no slices, so the functions
that must see them, and every function of a `Map`, take `*Array[T]` or `*Map[K, V]`: passing an `Array[own File]` or
a `Map[Str, own File]` by value would consume it, and there is no way to borrow it read-only except by pointer.

## 6. Enums and `?T`

An own enum or `?T` is consumed by matching it with `own`. Every branch then
owns its binding and must consume it. A branch with no binding, such as the
`none` case, has nothing to consume.

```
if own p as Packet.{
    Stream => close(own p.conn)
    else   => {}
}
// p is consumed on every arm

if let f = own maybe_file {
    close(own f)
}
// maybe_file is consumed on both paths
```

Matching without `own` borrows the variant for the branch and consumes
nothing: the outer value stays live after the `if`, and neither the narrowed
binding nor its own fields may be moved out.

## 7. Draining

A container of own elements is consumed by `consume`, which hands every
element to a block as an own value. `drain` does the same but leaves the
container usable and empty. Both are ordinary inline functions (blocks
chapter); nothing here is special to the checker.

```
for f in consume(own files) {
    if f.dirty then flush_and_close(own f)
    else close(own f)
}
// files is consumed
```

- The block parameter `f` is a path rooted in the block. Every path through
  the block must consume it. `continue` is allowed only after it is
  consumed.
- `break` and `return` inside the block are checked on the expanded code:
  they leave with the remaining elements unconsumed, so they are the usual
  `files not consumed` error. No separate rule exists.

Nesting works with no extra rule: an `Array[Array[own File]]` is consumed by a
`for` inside a `for`.

## 8. Composites by example

```
fn shutdown(p: own Server) {
    for c in consume(own p.conns) { close(own c) }
    close(own p.log)
}                                   // p consumed: all its own paths are
```

```
fn bad(p: own Server, cond: bool) {
    if cond { close(own p.log) }    // error: p.log consumed here but not in the else branch
    for c in consume(own p.conns) { close(own c) }
}
```

```
fn rotate(p: *mut Server, fresh: own File) {
    let own old = mem::replace(&mut p.log, own fresh)   // the only way out through *mut
    close(own old)
}
```

## 9. Errors

| Message                                        | Rule |
|------------------------------------------------|------|
| `own field in plain struct`                    | 1    |
| `File is own, write let own f`                 | 1    |
| `int is plain: write let n or let mut n`       | 1    |
| `X is own, write f(own x)`                     | 2    |
| `use of consumed path p.log`                   | 4.2  |
| `p is partially consumed`                      | 4.2  |
| `assignment would drop live own value p.log`   | 4.3  |
| `p.log not consumed at end of scope`           | 4.4  |
| `p.log consumed in then-branch but not in else` | 4.5 |
| `loop body consumes outer path p.log`          | 4.6  |
| `cannot consume through *mut, use replace, pop or swap_remove` | 4.7  |
| `cannot consume p.conn in a borrowing match, write if own p as` | 6    |
| `w is borrowed here and cannot be consumed; match with own` | 6    |
| `no get for Array[own File], use &a[i] or pop`    | 5    |
| `break inside a draining loop`                 | 7    |

## 10. Implementation

Ownership is checked in one linear walk over the function body, after types
are known.

- Before the walk, collect the path tree: one entry per path, holding its
  parent index and its first/last child index. Paths are numbered in
  preorder, so a subtree is a contiguous range.
- The state is one bit per path. Most functions fit in a `u64`; a small
  inline vector covers the rest. No allocation on the common path.
- Consume: set the bits of the subtree range, then walk up while all children
  of the parent are set.
- Use check: test the path's own bit and its subtree range.
- Branch: copy the bitset at the fork, walk each branch, compare at the join.
  Branches that end in a non-returning statement are skipped.
- Loop: copy at entry, walk the body, compare.
- Scope exit: mask the bits of the paths rooted in the scope, test for all
  set.

Nothing here needs a fixed point, a dataflow lattice, or an allocation per
statement. The cost is proportional to the number of statements plus the
number of paths.
