# Generics

Functions, structs and enums take type parameters in brackets after their
name. Each use with concrete types makes an instance, and every instance is
checked and compiled as ordinary code.

```
struct Pair[A, B] { first: A, second: B }
enum Tree[T] { Leaf: T, Node { left: *Tree[T], right: *Tree[T] } }

fn larger[T](a: T, b: T) -> T { return if a > b then a else b }
fn swap[A, B](p: Pair[A, B]) -> Pair[B, A] { return Pair(first = p.second, second = p.first) }
```

## 1. Names

A type parameter is a type name: CamelCase or a single capital (`T`, `Elem`).
It is visible in the declaration's signature and body. It takes no type
arguments and has no nested types.

## 2. Using a generic type

A generic type is written with its type arguments in brackets, like the
builtin ones: `Pair[int, Str]`, `Tree[f64]`, `Array[Pair[int, int]]`.

A constructor infers them from its fields: `Pair(first = 1, second = "x")` is
a `Pair[int, Str]`, `Tree.Leaf(5)` a `Tree[int]`. Where a type is expected,
it decides them instead: `let t: Tree[int] = Tree.Leaf(5)`. A match names the
generic without arguments, `if t as Tree.{ ... }`; the value's type supplies
them.

## 3. Calling a generic function

The type arguments are inferred from the arguments: each parameter's type is
matched against its argument's, through pointers, arrays, maps, optionals,
results and generic types. `*T` also matches a `T` passed by address, and
`?T` a plain `T`. `[]T` (the same type as `Slice[T]`) matches an `Array[T]`, a `[N]T` and a `Slice[T]`, and for `[]u8` a `Str` or `String`. A `Slice[T, m]` parameter binds `m` from the mark on its argument, as `*m T` does. A literal is `int` or `f64`. A type parameter that no
argument determines is taken from the type the context expects, matched
against the return type: with `fn make[T](cap: int) -> Stack[T]`, `let s:
Stack[Ship] = make(8)` makes `make[Ship]`. The expected type
comes from a `let` with a type, a parameter the call is passed to, a
`return`, a `set`. Arguments win over it. A type parameter that neither says, and that no
explicit type argument gives, is the error `cannot infer T for f: no
argument says what it is`.

Type arguments can be written instead, in brackets before the arguments:

```
let ships = make[Ship](1000)
let s = stack::make[Pair[int, Str]](8)
let n = size_of_thing[*u8]()
let t = x.tag[i64]()
```

They bind the type parameters in order and must name all of them: `make[int,
Str](1)` for a one-parameter `make` is the error `make takes 1 type argument,
got 2`. The function must be generic (`f is not generic, it takes no type
arguments`). The arguments are then checked against the instantiated signature
as usual. This is how a parameter that only the return type mentions is bound.
An explicit call and an inferred one with the same types share one instance.

The parser tells the two uses of `[` apart by looking ahead to the matching
`]`: if `(` follows, the brackets hold type arguments, otherwise they index.
Nothing is ever called through an index, so this is never ambiguous.

A constructor call writes the type's arguments instead: `Box[Ship].of(x)`
is `of[Ship]` for `fn Box.of[T](v: T) -> Box[T]` (functions chapter, 3b).

Inline functions can be generic: `fn each_pair[T](xs: []T, body:
#block(a: T, b: T))` works with `for a, b in each_pair(&xs)`.

## 4. Checking

A parameter `[plain T]` accepts copyable types and `[own T]` accepts linear types, including containers whose elements make them own. A bare `[T]` accepts either. The checker verifies the constraint at the call or type use before checking the instance. An instance is checked as if the
type arguments had been written in place of the parameters, so whatever the
body does must make sense for those types. Using `T` in a way one instance
does not support is an error in that instance, with a note naming it:

```
error: cannot move this own value out, use replace or pop
note: in get[File], instantiated here
```

This is how own-ness works across generics:
`fn get[T](xs: *Array[T], i: int) -> T` copies an element, which is fine for
`get[int]` and an error for `get[File]`. Separate functions cover the two cases where it matters (`consume`
and a version that hands out own elements).

## 5. Compilation

Generic declarations are not checked or compiled by themselves. An instance
is made once per declaration and list of type arguments: the declaration is
parsed again from its tokens into fresh nodes, its signature is resolved
with the parameters bound, and its body is checked after the code that
needed it. Instances that make further instances are handled the same way.
Each function instance is compiled once, as its own symbol.

A generic that instantiates itself with ever larger types is stopped after
20000 instances.

## 6. Mutability parameters

A lowercase name among the type parameters, `[T, m]`, is a mutability
parameter. It stands for `mut` or for nothing, and is written where `mut`
would go after a `*`: `*m T` is `*mut T` or `*T`, decided per instance.

```
fn at[T, m](xs: *m Array[T], i: int) -> *m T { return &m xs[i] }
fn join[A, B, m, n](a: *m Set[A], b: *n Set[B], body: #block(e: Entity, x: *m A, y: *n B))
struct View[T, m] { p: *m T }

let mut p = at(&mut xs, 0)       // at[int, mut]: p is a *mut int
let q = at(xs, 0)                // at[int, ro]: q is a *int
for e, mut x, y in join(&mut a, &b) { }   // join[A, B, mut, ro]: x is a *mut A, y a *B
let v: View[int, mut] = View(p = &mut xs[0])
at[int, ro](xs, 0)
```

- **Binding.** A call binds a mutability parameter from the mark on the
  argument whose type names it: `&mut x`, `mut p` or `mut x.f()` binds
  `mut`, and `x`, `&x` or a plain `p` binds `ro`, whatever the type of `p`.
  The mark decides, not the pointer's type, so the rule that a call without
  `&mut` or `mut` changes nothing holds for generic functions too. A struct
  argument binds it from the struct's own argument, `View[int, mut]`; a
  result's `*m T` binds it from the type the context expects when nothing
  else does. Written type arguments spell it `mut` or `ro`, in the
  parameter's position, and name every parameter as for types.
- **Instances.** The binding joins the type arguments in the instance's key,
  so `join[Pos, Vel, mut, ro]` and `join[Pos, Vel, ro, ro]` are two
  instances, and an error inside one names it. There is no instance for a
  call that marks one parameter two ways: `both(&mut a, b)` for `a: *m T, b:
  *m T` is the error `m is mut for one argument and read-only for another`.
- **In the body.** `&m place` is `&mut place` in a `mut` instance and
  `&place` in a `ro` one; `m p` and `m x.f()` are `mut p` and `mut x.f()`,
  or the bare operand. A body is checked per instance like any generic's
  (section 4), so `set` through a `*m` pointer is fine in the `mut` instance
  and `read-only` in the `ro` one, with the note naming it. A binding the body
  writes through is `let mut` or `for ..., mut x` whatever `m` is: a `mut`
  binding of a read-only pointer only reads, an unmarked binding of a `*mut`
  cannot write. A `*m` pointer passes to a `*m` parameter of another function
  with the mark `m p`, to a `*T` one as any pointer does.
- **Block parameters** `x: *m A` resolve with the instance, so the loop head
  is checked as ever: `mut x` writes through a `*mut A`, and a write through
  an unmarked `x` is the usual `needs mut` error.
- **Where a type goes**, `mut` and `ro` are the error `mut is a mutability
  argument, not a type`; a type where a mutability parameter goes, `View[int,
  int]`, is `m is a mutability parameter of View: write mut or ro, not int`,
  and the other way round `T is a type parameter of View: mut is a
  mutability, not a type`.

The standard library leans on it. `Slice[T, m]` is the slice type: `Slice[T]`
has read-only elements and `Slice[T, mut]` writable ones, `a.slice(i, j)`
gives one and `mut a.slice(i, j)` the other, and `[]T` and `[]mut T` are
other spellings of `Slice[T]` and `Slice[T, mut]`. A trailing mutability argument left
out is `ro`, which is why `Slice[T]` still reads as before. `mem::at[T,
m](p: *m T, i: int) -> *m T` follows the mark, `mem::at(mut p, i)` for a
`*mut`. A generic type's `op::index[T, m]` and `op::each[T, m]` serve reads and
writes with one declaration each (functions chapter, 3a).

In the checker a mutability argument is a type of its own kind, one of the
two fixed types `ro` and `mut`, so instances, their keys, `tenv` and the
inference buffers carry it as they carry a type. While the arguments of a
call are inferred, `*m T` resolves to a pointer whose mutability is a
placeholder, and the marks on the arguments bind it; a fresh instance body
has its `&m` and `m` nodes rewritten to `&mut`, `&`, `mut` or nothing before
it is checked, so nothing after the parser knows the names.

## 7. Type ids

`#typeid(T)` is an `int` that names the type `T` within one program: the same
for every use of the same type, different for any other type. The numbers
start at 0 and are handed out in the order the checker first meets each type
in a `#typeid`, so they stay small and an `Array` indexed by one is a table
keyed by type. They hold for one build only: another program, or the same
one changed, may number its types differently, so a type id is never
written to a file or sent to another program.

```
fn register[T](allocator: *mut mem::Allocator, r: *mut Registry, name: Str) {
    let i = #typeid(T)
    while r.names.len() <= i { mut r.names.push(mut allocator, "") }
    set r.names[i] = name
}
```

- **Exact types.** Two types written differently are different: `*T` and
  `*mut T`, `Slice[T]` and `Slice[T, mut]`, `Pair[int, Str]` and
  `Pair[Str, int]`, `int` and `i32`. `int` and `i64` are one type, and so are
  `[]T` and `Slice[T]`.
- **Generics.** In a generic body `#typeid(T)` is checked per instance (section
  4), so `id_of[int]` and `id_of[Str]` give different numbers, and
  `#typeid(Events[E])` differs for every `E`.
- **A constant.** The number is fixed when the instance is checked and costs
  nothing at run time.

It is how a library keys data by type, as Rust's `TypeId` does: an ECS keeps a
map from `#typeid(T)` to its component id, per world.

When the first type parameter of a declared hook occurs only in its result, supply it at the call site. For example, `json::from_json[Point](mut r, mut allocator)` selects the implementation for `Point`.

A generic function may implement a declared hook. The checker matches its signature against the declaration using type and mutability placeholders. Each concrete call then instantiates the chosen implementation through the ordinary inference rules.
