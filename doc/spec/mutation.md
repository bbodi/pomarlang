# Mutation and pointers

Every mutation is visible in the source at the place it happens and at the
call site that allows it. The marks are:

| Mark          | Meaning                                              |
|---------------|------------------------------------------------------|
| `set p = v`   | a write to the place `p`                             |
| `f(&mut x)`   | the address of `x` is taken and the call may write through it |
| `f(mut p)`    | the pointer `p` is passed forward as `*mut`           |
| `&mut x`      | a mutable pointer to `x` is created in an expression |
| `own x`       | `x` is handed over, it is gone after this            |

## 1. Bindings

`let x = v` creates a read-only binding. `let mut x = v` creates a writable
one. Only a writable binding may be assigned with `set`, and read-only is
deep: nothing reachable from a `let` binding can be written, through any
pointer (section 5).

```
let mut total = 0
set total = total + 1
set total += 1          // sugar for the line above
set p.x = 5             // p is let mut
set arr[i] = 5          // arr is let mut

let r = &mut nodes[0]            // r: *mut Node, but a plain let: read-only
set r.value = 5                 // error: read-only: r needs mut to write through it
```

`set` is the only assignment form. `=` outside `let`, `set`, named arguments,
and struct literals is a syntax error.

A `let mut` is writable only while it changes. One that never changes is an
error. One last read five or more statements past its last change is a warning
(`--deny-warnings` makes it fail): the value is settled, so settle it in one expression,
an `if … then … else` or a block expression (blocks chapter, 7). The count is of
the statements of the block the `let mut` is in, a nested block being one of them,
so comments, blank lines and the formatter's line breaks never turn it on or off:

```
let mut bg = mix(col.bg, col.bg_hover, st.hover)   // warning: bg stays mut after its last change
if r.pressed {
    set bg = col.bg_press
}
... many lines ...
set n.bg = bg

let bg = {
    let mut c = mix(col.bg, col.bg_hover, st.hover)
    if r.pressed {
        set c = col.bg_press
    }
    c
}
```

A change is a `set` of it or of a part of it, a `&mut` of it handed to a call,
or a `mut` argument or receiver. A `&mut` of it kept anywhere else, or given
to a call that returns a pointer, ends the check: the writes go on through it.

Every writable root has `mut` or `own` written at it: `let mut x`, `let own
x` (section 1 of the ownership chapter), a parameter of type `*mut T` (the caller wrote `&mut` or
`mut`), a `mut` by-value parameter (the callee's copy), or an own parameter (the caller wrote `own`).

## 2. Parameters

A by-value parameter of a plain type is read-only unless it is declared `mut`. `set` on it is an error,
`&mut` of it is an error, and every `*mut` reached through it reads as `*`
(section 5). The caller passed it without a mark, so nothing reachable from
it may change, through any depth.

```
struct Span { ptr: *mut u8, len: int }

fn fill(s: Span, v: u8) {
    set s.ptr[0] = v     // error: read-only, s is a by-value parameter
}
fn fill(s: *mut Span, v: u8) {
    set s.ptr[0] = v     // ok, called as fill(&mut buf, v)
}
```

A pattern binding (`if let x = ...`, a `for` variable, a block parameter) is
read-only like a `let`, and deeply so: a `*mut` pointer in it reads as `*`.
To write through it, write `mut` at the binding, exactly as with `let mut`:

```
if let mut p = get_ptr(&mut counts, word) { set *p += 1 }
for mut p in &mut points { set p.x = 0 }     // points is let mut; `mut points` for a *mut Array
sort_by(&mut xs, { mut a, b => ... })
```

A `for mut` has two forms, told apart by the mark on the container:

```
for mut p in &mut points { set p.x = 0 }         // p: *mut Point into points: the loop writes points
for mut row in rows { set row.hp = 1 }           // rows: Array[*mut Row]. row: *mut Row, a copy: the loop writes the rows
for mut slot in &mut rows { set *slot = other }  // slot: *mut *mut Row: the loop stores another pointer in rows
```

With no mark the container is only read: the variable is the loop's own copy of
an element, there to write through a `*mut` it holds. It works over an Array, a
`[N]T`, a writable slice, a Map's keys and values, and a Channel's messages.
The copy is bound like a `*mut T` parameter: the binding stays as it is, and
every `*mut` in it keeps its `mut`. So `set row.hp = 1`, `heal(mut row)`,
`set band.group.hp = 1` and `render(mut band)` (a `mut` by-value parameter)
all work. Four things are errors:

- The element type holds no `*mut`. A copy of it writes nothing, so this is the
  mutate-a-copy mistake: `for mut needs &mut a: a copy of Point holds no *mut to
  write through`.
- The container is read-only where the loop is (a `let`, a read-only parameter,
  reached through a `*T`, a `Slice[T]`). Its elements read as `*T` (section 5):
  `rows is read-only here, and so is what its elements point at`. A Channel is
  exempt: a message is received, not read in place, just like `.recv()`
  (section 6). `for mut x in h.queue` works through a `*H`.
- A write that lands in the copy itself, crossing no pointer: `set row = other`,
  `set band.first = 1`, `&mut row`, `mut band.items.push(..)`. The copy ends
  with the pass, so the write would be lost. A `set` says so: `row is the
  loop's copy of an element: this set is lost`. A `[]mut T` the copy holds is
  written through a binding of its own, as everywhere (section 5):
  `let mut view = row`. An `&mut` of the copy says the same.
- `mut` on a variable other than the last: `for mut i, x in a`, `for mut k, v
  in m`. The last variable is the element; an index or a key is never written
  through, so the error says `only the last loop variable takes mut`.

`if let` through a pointer to an optional binds a pointer into it. When the
subject is `&mut place`, or any expression of type `*mut ?T`, and it holds
`some`, the binding is a `*mut T` into the payload, so writes land in the
original; without `mut` it is a read-only `*T`. A subject of type `*?T` gives
`*T` only (`mut` there is an error).

```
if let mut s = &mut p.elems[i] { set s.hp = 1 } else { ... }
fn hit(p: *mut ?Ship) { if let mut s = p { set s.hp -= 1 } }
```

`if let mut s = opt` (no pointer) still binds a copy. The binding is a
pointer into the subject's place: if that is a local, it cannot be returned or
stored past the function, like `&mut local`. A `T | E` behind a pointer is not
supported: `if let through a pointer needs an optional`.

A parameter declared `mut` is the callee's writable copy of a plain value. It
is a writable root, as if declared `let mut`: `set` works, `&mut` may be taken
of it, and its `*mut` fields keep `mut`. If the copy contains a writable pointer or slice, the caller marks a writable place with `mut`. Changing a field of the copy affects the caller only through such a reference. A
parameter of an own type takes the value and is writable the same way: the
caller marked it `own`, so it gave up everything reachable from it. The mode
follows the type, so `own` is never written on a parameter: `own f: own File` is
the error `own is on the type: write f: own File`, and `mut f: own File` is
`File is own and writable already: write f: own File`. A generic `mut x: T` is
allowed, since `T` may turn out plain, and `x: own T` takes own types only. A
pointer or `#block` parameter can be neither `own` nor `mut`.

```
struct Band { y0: int, y1: int, px: *mut Array[u32] }

fn render(mut b: Band) {
    for y in b.y0..b.y1 { set b.px[y] = shade(y) }    // ok: b is render's copy
}
render(Band(y0 = 0, y1 = 8, px = &mut img))
```

The caller writes `own` when the value is of an own type, even for a temporary:
`close(open(p))` is the error `close takes f by own, write close(own ...)`. A plain
value such as `Band` is copied, but `render(mut b)` can write the pixels that `b` points at.
One reached through a read-only binding that holds a `*mut` cannot be given to a
`mut` parameter: the copy could write through it.
A temporary given to the first parameter `x: T` of a function that returns
`T` comes back as the result, so no mark is needed either.
That is what makes a builder chain read plainly, in either call form:

```
let d = div::div(mut c).column().p(16.0)           // column and p take mut Div, return Div
let d = div::p(div::column(div::div(mut c)), 16.0) // the same
open(p).close()          // error: close takes f by own, write close(own ...): close gives no File back
```

A spawned function's argument is checked like a call through the pointer: an own value
needs the mark, a plain one is copied to the thread. The argument must be
writable when its type holds a `*mut` and the parameter is `own` or `mut`, exactly like
`mut p` (section 4): a plain `let` or a read-only parameter cannot be handed on, or the
callee would write through a pointer its caller only lent read-only.

A parameter of type `*mut T` is a writable root too: the
caller wrote `&mut` or `mut`. Every other parameter is read-only.

```
fn close_all(arr: Array[own File]) {
    for f in consume(own arr) { close(own f) }
}
```

## 3. Pointer types

`*T` is a read-only pointer, `*mut T` a mutable one. They are plain types:
first-class, copyable, storable in locals, fields, and containers.

| Expression   | Type                                              |
|--------------|---------------------------------------------------|
| `&x`         | `*T` where `x: T`                                 |
| `&mut x`     | `*mut T`, requires `x` to be writable (section 5) |
| `*p`         | `T`, a place; writable only if `p: *mut T`        |
| `p.f`        | auto-deref, same as `(*p).f`                      |
| `p[i]`       | auto-deref for pointers to arrays                 |

`*mut T` converts to `*T` implicitly. `*T` never converts to `*mut T`.
`#cast` can do it, is unchecked, and is greppable.

A generic function can leave the choice to its caller: `*m T` with a
mutability parameter `m` is `*mut T` in a call whose argument is marked and
`*T` in one whose argument is not (generics chapter, section 6).

So the pointer kind stored in a field decides what can ever be done through
that field. A `next: ?*Node` field can be reassigned, but the node behind it
is frozen for everyone who reaches it this way. A list that is mutated
through its links needs `next: ?*mut Node`, and every function that fills
it takes `*mut Node`.

The compiler rejects direct stack escapes within a function. The caller keeps borrowed
storage alive across calls, frees and resets. Native debug builds can report a later access
through a recorded pointer. See the [memory contract](memory.md#views-of-stack-memory)
for the scope of each check. Pointers to the same type may alias. A `u8` pointer can also
access any object's bytes. See [pointer casts and aliasing](ffi.md#pointer-casts-and-aliasing).

## 4. Call sites

Every `*mut T` argument is marked. This is the central rule of the
language. The mark also says what is passed: `&mut x` takes the address of
`x`, `mut p` passes the pointer `p` forward. A reader never has to know
whether a name is a value or a pointer to tell what the callee receives.

| Parameter type       | Argument       | Mark required        |
|----------------------|----------------|----------------------|
| `T`, plain           | `f(x)`         | none, `x` is copied  |
| `mut x: T`, plain | `f(mut x)` when `T` contains a writable reference, otherwise `f(x)` | a writable place lends access; a temporary goes straight in |
| `own T`              | `f(own x)`     | `own`, always; the callee owns `x` and may write it |
| `*T`                 | `f(x)`         | none, the address is taken implicitly |
| `*mut T`, argument is a binding `x: T` | `f(&mut x)` | `&mut`, the address is taken |
| `*mut T`, argument is already a `*mut T` | `f(mut p)` | `mut`, the pointer is passed along |
| `*T`, argument is a `*mut T` | `f(p)`   | none, it converts to `*T` and the callee cannot write |

A `mut` mark on an argument whose parameter only reads it is an error.
A missing mark is an error that names the fix: `g takes *mut Buf, write
g(&mut buf)` or `write g(mut p)`, depending on the argument's type. `mut x`
on a value that is not a pointer is an error: `x is not a pointer, write
&mut x`. `&mut p` on a pointer gives a `*mut *mut T`, which the normal type
check rejects.

A dot-call marks its receiver with one word, `mut`, whatever the receiver is: `mut x.f(a)` is `f(&mut x, a)`
for a value `x` and `f(mut p, a)` for a `*mut` pointer `p`; `(mut x).f(a)` is the same. The receiver may be a field or
an element path, `mut b.items[i].push(mut allocator, v)`. In a chain the `mut` marks the receiver of the last call it covers, and
parentheses pick another: `mut a.get().put(v)` says put writes what get gives, `(mut a.get().fix()).show()` says
fix does, and `(mut a.get()).fix()` that get writes `a` and hands fix the `*mut` it gives, which needs no second
mark (the same for `bump(mut ps.first_mut())`, and `(mut xs.slice(0, 2)).fill(0)`, whose writable view fill writes). Each
call that writes is marked once. `mut x.len()`, where the
function only reads, is the error `len only reads x: drop the mut`. Without a call, `mut p` stays the mark of a
pointer argument. `(&mut x).f()` is reported with `mut x.f()`.

A plain struct that holds a `*mut` field (or mutable slice/container) passed to a
`mut` by-value parameter requires a `mut` mark at the call site (`render(mut band)`),
because the callee may write through that field (section 2).

## 5. Deep read-only

A value is **read-only** if its root is a `let` binding or a read-only
parameter, or it is reached through a `*T`, or it was copied from a
read-only value. Read-only is
deep: a field or element of a read-only value is read-only, and a
pointer-typed field read from it yields `*`, never `*mut`.

```
struct Pool { buf: *mut Buf, n: int }

fn inspect(p: *Pool) {
    set p.n = 1          // error: read-only, reached through *Pool
    set p.buf.x = 1      // error: p.buf is *Buf here, not *mut Buf
    let b = p.buf        // b: *Buf
}

fn bump(p: *mut Pool) {
    set p.n = 1          // ok
    set p.buf.x = 1      // ok
}
```

Indexing follows the same rule: `arr[i]` through `*Array[T]` is read-only,
through `*mut Array[T]` writable. The builtin `Slice[T]` is the model case: its `ptr` is declared `*mut T`,
so in a `[]T` (that is `Slice[T]`) `s.ptr` reads as a `*T` and no element can be set. A `[]mut T` (that is
`Slice[T, mut]`) is written through a `let mut` binding or a `mut` parameter, where `s.ptr` is a `*mut T`
(memory chapter, section 6): `fn zero(mut xs: []mut int) { set xs[0] = 0 }`.

A read-only value can be read, copied into a `let` (the copy stays
read-only), and passed by value to another function (where it is read-only
again by section 2). It cannot escape into a place where its `*mut` would
come back: storing it into a field, returning it, or using it in a struct
literal is an error when its type contains a `*mut`. For types without a
`*mut` inside, read-only changes nothing and is not tracked.

A place is **writable** if its root is a writable binding (section 1), and
it is reached from there through fields, elements, and `*mut` only. `set`
and `&mut` require a writable place.

## 6. The invariant

For a call `f(x)` with no `&mut x`, no `mut x`, and no `own x`:
nothing reachable from `x` changes through safe calls, except the synchronized state of
`std/thread`’s primitives (`AtomicInt`, `AtomicBool`, `Channel[T]`, `Mutex`, `Condvar`, `WaitGroup`).
A channel’s queue can change through a shared handle; its messages follow the ordinary mutation and ownership rules.

Explicit escape hatches are `#cast` from `*T` to
`*mut T`, and `#unsafe` writes to a global. `std/thread` uses the first for
its atomics, which threads write through a read-only pointer (threads
chapter, section 5).

### Globals

A `let` at the top of a module is a global. Like any `let` it is read-only,
deeply. A global that changes is declared `#unsafe let mut`, and every write
to it is marked as well:

```
#unsafe let mut hits = 0
#unsafe let mut log: Array[Str] = []

fn record(s: Str) {
    #unsafe set hits += 1          // set, +=, a field, an element: #unsafe set
    push(#unsafe &mut log, mut allocator, s)  // its address for a *mut parameter: #unsafe &mut
    #unsafe mut log.push(mut allocator, s)    // the same as a dot-call: #unsafe mut
    println(hits)                  // a read needs no mark
}
```

Outside the mark a global `let mut` reads like a `let`: deep read-only, so a
`*mut` field read from it is a `*T` and gives no way to write. The mark sits
on the write, where a reader of the function sees it; a caller of `record`
does not, and that is the hole `#unsafe` names. A pointer taken with
`#unsafe &mut` writes without further marks, like any `*mut`.

So a `*mut` kept in a global is read back as a `*mut` through that pointer,
and the read is a marked one:

```
#unsafe let mut POOL: ?*mut Pool = none

fn shared() -> *mut Pool {
    return *(#unsafe &mut POOL) orelse panic("start was not called")
}
```

A local that holds the pointer is a `let mut`; through a `let` it is read-only again.

Most state has a better home: a struct made in `main` and passed by `*mut`
(`web::run` hands one to every frame), or a global `let` that is constant
data (`let TABLE = [1, 2, 3]`). `#unsafe let mut` is for what has
none, such as what a C callback without a user pointer reaches.

## 7. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `assignment needs set: write set x = 5`        | 1       |
| `read-only, reached through a read-only value` | 5       |
| `s is a parameter; parameters are read-only: copy it into a let mut, or take s: *mut S to write the caller's` | 2 |
| `f takes b by own, write f(own b)`             | 2       |
| `B is plain, nothing changes hands: write f(b)` | 2      |
| `count is not let mut: declare it let mut`     | 1       |
| `for mut needs &mut a: a copy of T holds no *mut to write through` | 2 |
| `rows is read-only here, and so is what its elements point at: for mut has nothing to write through` | 2 |
| `row is the loop's copy of an element: this set is lost` | 2 |
| `x is let mut but never changed: declare it let` | 1     |
| `x stays mut after its last change, N statements on: build it in a block so let x holds the result` (warning) | 1 |
| `read-only value cannot be stored as Span`     | 5       |
| `cannot take &mut of a read-only place`        | 5       |
| `g takes *mut Buf, write g(&mut buf)`          | 4       |
| `x is not a pointer, write &mut x`             | 4       |
| `nothing to mutate`                            | 4       |
| `*T does not convert to *mut T`                | 3       |
| `hits is a global, write #unsafe set`          | 6       |
| `log is a global, write #unsafe &mut`          | 6       |
| `#unsafe set marks a write to a global let mut` | 6      |
| `#unsafe &mut marks a write to a global let mut` | 6     |
| `LIMIT is a global let, it does not change`    | 6       |
| `a global that changes is marked: write #unsafe let mut` | 6 |
| `#unsafe marks a global let mut, and this let does not change` | 6 |
| `static is gone: a global is let x = v, or #unsafe let mut x = v when it changes` | 6 |

## 8. Implementation

Pointer types carry one `mut` bit. Every type carries one "contains `*mut`"
bit, computed when the type is built, exactly like own-ness.

The checker carries one `readonly` bit on each value it types. The bit
starts set for a `let` binding and a read-only parameter, clear for `let
mut`, a `*mut` parameter, and a `mut` or `own` parameter. It is set
when a `*T` is dereferenced. It is
copied through field access, indexing, and `let`. With the bit set,
pointer-typed results lose `mut`. `set` and `&mut` check the bit. Storing,
returning, or placing in a literal a read-only value whose type contains
`*mut` is rejected. At a call, the parameter type being `*mut T` decides
whether a mark is required, and the argument's type decides which one.

No flow analysis is involved. For types without a `*mut` inside, the bit is
never consulted, so the common case costs nothing.
