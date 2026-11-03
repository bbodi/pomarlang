# Generics

Functions, structs and enums take type parameters in brackets after their
name. Each use with concrete types makes an instance, and every instance is
checked and compiled as ordinary code.

```
struct Pair[A, B] { first: A, second: B }
enum Tree[T] { Leaf: T, Node { left: *Tree(T), right: *Tree(T) } }

fn max[T](a: T, b: T) -> T { return if a > b then a else b }
fn swap[A, B](p: Pair(A, B)) -> Pair(B, A) { return Pair(first = p.second, second = p.first) }
```

## 1. Names

A type parameter is a type name: CamelCase or a single capital (`T`, `Elem`).
It is visible in the declaration's signature and body. It takes no type
arguments and has no nested types.

## 2. Using a generic type

A generic type is written with its type arguments in parentheses, like the
builtin ones: `Pair(int, Str)`, `Tree(f64)`, `Array(Pair(int, int))`.

A constructor infers them from its fields: `Pair(first = 1, second = "x")` is
a `Pair(int, Str)`, `Tree.Leaf(5)` a `Tree(int)`. Where a type is expected,
it decides them instead: `let t: Tree(int) = Tree.Leaf(5)`. A match names the
generic without arguments, `if t as Tree.{ ... }`; the value's type supplies
them.

## 3. Calling a generic function

The type arguments are inferred from the arguments: each parameter's type is
matched against its argument's, through pointers, arrays, maps, optionals,
results and generic types. `*T` also matches a `T` passed by address, and
`?T` a plain `T`. `*[T]` matches an `Array(T)`, a `[N]T` and a `Slice(T)`, and for `*[u8]` a `Str` or `String`. A literal is `int` or `f64`. A type parameter that no
argument determines is taken from the type the context expects, matched
against the return type: with `fn make[T](cap: int) -> Pool(T)`, `let p:
pool::Pool(Ship) = pool::make(8)` makes `make[Ship]`. The expected type
comes from a `let` with a type, a parameter the call is passed to, a
`return`, a `set`. Arguments win over it. A type parameter that neither says, and that no
explicit type argument gives, is the error `cannot infer T for f: no
argument says what it is`.

Type arguments can be written instead, in brackets before the arguments:

```
let ships = make[Ship](1000)
let p = pool::make[Pair(int, Str)](8)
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

A constructor call writes the type's arguments instead: `pool::Pool(Ship).make(1000)`
is `make[Ship]` for `fn make[T](cap: int) -> Pool(T)` (functions chapter, 3b).

Inline functions can be generic: `fn each_pair[T](xs: *[T], body:
#block(a: T, b: T))` works with `for a, b in each_pair(&xs)`.

## 4. Checking

There are no constraints on type parameters. An instance is checked as if the
type arguments had been written in place of the parameters, so whatever the
body does must make sense for those types. Using `T` in a way one instance
does not support is an error in that instance, with a note naming it:

```
error: cannot move this own value out, use replace or pop
note: in get[File], instantiated here
```

This is how own-ness works across generics: `fn get[T](xs: *Array(T), i: int)
-> T` copies an element, which is fine for `get[int]` and an error for
`get[File]`. Separate functions cover the two cases where it matters (`consume`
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
