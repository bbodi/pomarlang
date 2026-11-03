# Mutation and pointers

Every mutation is visible in the source at the place it happens and at the
call site that allows it. There is no `mut` keyword on bindings or
parameters. The marks are:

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

let r = ptr_at_mut(&mut nodes, 0)   // r: *mut Node, but a plain let: read-only
set r.value = 5                 // error: r is not let mut
```

`set` is the only assignment form. `=` outside `let`, `set`, named arguments,
and struct literals is a syntax error.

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
stored past the function, like `&mut local`. A Result behind a pointer is not
supported: `if let through a pointer needs an optional`.

A parameter declared `mut` is the callee's writable copy of a plain value. It
is a writable root, as if declared `let mut`: `set` works, `&mut` may be taken
of it, and its `*mut` fields keep `mut`. The caller passes it without a mark,
and nothing of the caller's changes but what the copy's `*mut` fields reach. A
parameter declared `own` takes an own value and is writable the same way: the
caller marked it `own`, so it gave up everything reachable from it. The mode
follows the type. An own type's parameter must be declared `own`, and `own` on a
plain type is the error `Band is plain: write mut b: Band for a writable copy,
or b: Band`. A generic `own x: T` is allowed, since `T` may turn out own. A
pointer or `#block` parameter can be neither `own` nor `mut`.

```
struct Band { y0: int, y1: int, px: *mut Array(u32) }

fn render(mut b: Band) {
    for y in b.y0..b.y1 { set b.px[y] = shade(y) }    // ok: b is render's copy
}
render(Band(y0 = 0, y1 = 8, px = &mut img))
```

The caller writes `own` when the value is of an own type, even for a temporary:
`close(open(p))` is the error `close takes f by own, write close(own ...)`. A plain
value such as `Band` is copied into the parameter, so `render(b)` needs no mark, and
`render(own b)` is the error `Band is plain, nothing changes hands: write render(b)`.
One reached through a read-only binding that holds a `*mut` cannot be given to a
`mut` parameter: the copy could write through it.
A temporary given to the first parameter `own x: T` of a function that returns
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
fn close_all(own arr: Array(own File)) {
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

So the pointer kind stored in a field decides what can ever be done through
that field. A `next: ?*Node` field can be reassigned, but the node behind it
is frozen for everyone who reaches it this way. A list that is mutated
through its links needs `next: ?*mut Node`, and every function that fills
it takes `*mut Node`.

Pointers are not checked for lifetime or aliasing. A pointer to a freed
buffer, or to an own value that was later consumed, dangles and nothing
reports it. Ownership protects own values; pointers are the programmer's job,
as in C.

## 4. Call sites

Every `*mut T` argument is marked. This is the central rule of the
language. The mark also says what is passed: `&mut x` takes the address of
`x`, `mut p` passes the pointer `p` forward. A reader never has to know
whether a name is a value or a pointer to tell what the callee receives.

| Parameter type       | Argument       | Mark required        |
|----------------------|----------------|----------------------|
| `T`, plain           | `f(x)`         | none, `x` is copied  |
| `own x: T`, plain or own | `f(own x)` | `own`, always; `x` is copied and the callee may write through it |
| `*T`                 | `f(x)`         | none, the address is taken implicitly |
| `*mut T`, argument is a binding `x: T` | `f(&mut x)` | `&mut`, the address is taken |
| `*mut T`, argument is already a `*mut T` | `f(mut p)` | `mut`, the pointer is passed along |
| `*T`, argument is a `*mut T` | `f(p)`   | none, it converts to `*T` and the callee cannot write |

A mark on a parameter that is not `*mut T` is an error: `nothing to mutate`.
A missing mark is an error that names the fix: `g takes *mut Buf, write
g(&mut buf)` or `write g(mut p)`, depending on the argument's type. `mut x`
on a value that is not a pointer is an error: `x is not a pointer, write
&mut x`. `&mut p` on a pointer gives a `*mut *mut T`, which the normal type
check rejects.

A dot-call marks its receiver with one word, `mut`, whatever the receiver is: `mut x.f(a)` is `f(&mut x, a)`
for a value `x` and `f(mut p, a)` for a `*mut` pointer `p`; `(mut x).f(a)` is the same. The receiver may be a field or
an element path, `mut b.items[i].push(v)`. In a chain the `mut` marks the receiver of the last call it covers, and
parentheses pick another: `mut a.get().put(v)` says put writes what get gives, `(mut a.get().fix()).show()` says
fix does, and `(mut a.get()).fix()` that get writes `a` and hands fix the `*mut` it gives, which needs no second
mark (the same for `bump(mut ps.ptr_at_mut(0))`, and `(mut xs.slice(0, 2)).fill(0)`, whose writable view fill writes). Each
call that writes is marked once. `mut x.len()`, where the
function only reads, is the error `len only reads x: drop the mut`. Without a call, `mut p` stays the mark of a
pointer argument. `(&mut x).f()` is reported with `mut x.f()`.

A plain struct that holds a `*mut` field is passed by value without a mark.
The callee may write through that field; the field's type already says so.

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

Indexing follows the same rule: `arr[i]` through `*Array(T)` is read-only,
through `*mut Array(T)` writable. The builtin `Slice(T)` is the model case: its `ptr` is declared `*mut T`,
so through `*[T]` (that is `*Slice(T)`) or a `let` binding `s.ptr` reads as a `*T` and no element can be set,
through `*mut [T]` or a `let mut` binding `s.ptr` is a `*mut T` (memory chapter, section 4a).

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
nothing reachable from `x` is changed by the call, through any number of
pointers and fields, anywhere down the call tree.

The only ways around it are marked, and greppable: `#cast` from `*T` to
`*mut T`, and `#unsafe` writes to a global.

### Globals

A `let` at the top of a module is a global. Like any `let` it is read-only,
deeply. A global that changes is declared `#unsafe let mut`, and every write
to it is marked as well:

```
#unsafe let mut hits = 0
#unsafe let mut log = Array(Str).with_cap(64)

fn record(s: Str) {
    #unsafe set hits += 1          // set, +=, a field, an element: #unsafe set
    push(#unsafe &mut log, s)      // its address for a *mut parameter: #unsafe &mut
    #unsafe mut log.push(s)        // the same as a dot-call: #unsafe mut
    println(hits)                  // a read needs no mark
}
```

Outside the mark a global `let mut` reads like a `let`: deep read-only, so a
`*mut` field read from it is a `*T` and gives no way to write. The mark sits
on the write, where a reader of the function sees it; a caller of `record`
does not, and that is the hole `#unsafe` names. A pointer taken with
`#unsafe &mut` writes without further marks, like any `*mut`.

Most state has a better home: a struct made in `main` and passed by `*mut`
(`web::run` hands one to every frame), or a global `let` computed once at
startup (`let TABLE = build_table()`). `#unsafe let mut` is for what has
none, such as what a C callback without a user pointer reaches.

## 7. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `assignment outside set`                       | 1       |
| `read-only, reached through *T`                | 5       |
| `read-only, s is a by-value parameter`        | 2       |
| `f takes b by own, write f(own b)`             | 2       |
| `read-only value cannot be passed by own`      | 2       |
| `r is not let mut`                             | 1       |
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
