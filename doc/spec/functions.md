# Functions, calls, numbers

## 1. Declaration

```
fn draw(img: *Image, x: int, y: int, alpha: f32 = 1.0, loc: SourceCodeLocation = #caller_location) -> Nothing | DrawError
```

Parameter modes are in the type (mutation chapter): `T` by value, `*T`,
`*mut T`. An own type by value is consumed by the callee.

A module has one function per name and first parameter type. Functions share
a name when the first parameter of each is of a named type, by value or
through a pointer, and the types differ:

```
fn destroy(ui: *mut Ctx) { ... }
fn destroy(app: *mut App) { ... }   // fine: Ctx and App
fn destroy(app: *App, now: bool)    // error: destroy already declared for App
```

Only the first parameter tells them apart. A function with no parameter, or
whose first parameter is a type parameter or an unnamed type (`[]T`, `*fn`),
shares its name with no other. A module's files are one module, so the rule
holds across them. There is no other overloading. The built-in containers
have constraint cases, which are not visible to user code: a `#builtin fn` of
std may be declared twice, once for `[plain T]` and once for `[own T]`.

## 2. Calls

Positional arguments come first, then named ones. A parameter with a
default can only be passed by name, so adding a default never shifts
existing calls. A block is the exception: it may follow named arguments
(blocks chapter, 2).

```
draw(img, 10, 20)
draw(img, 10, 20, alpha = 0.5)
draw(img, x = 10, y = 20)
```

Call-site marks are mandatory and are the mutation chapter's table:
`f(&mut x)`, `f(mut p)`, `f(own x)`.

`#caller_location` is a parameter default only. Each call that leaves the parameter out passes its own
file and line as a `SourceCodeLocation`, a plain struct in std/core.pmr. Logging and the memory
functions use it to name the line that asked.

### 2b. Which function a bare call names

`f(x)` looks for `f` in this order, and the first one found is the call:

1. a local: a `#block` parameter, or a local holding a `*fn`;
2. a function or `*fn` global of the current module;
3. a builtin (`print`, `min`, `push`, ...);
4. a `pub` function or `*fn` global of a module brought in by `use` (modules chapter, 2a).

```
import "std/math"
use math

fn half(x: f64) -> f64 { return x / 2.0 }

fn main() {
    let a = half(3.0)          // this module's
    let b = min(a, 1.0)        // the builtin
    let c = lerp(a, b, 0.5)    // math::lerp, through the use
}
```

A bare value name (`f` without a call, `TAU`) follows the same order. The
qualified form `math::lerp` always works and always means the module's.
`x.f(y)` is not a bare call: it looks up `f` as section 3 says, uses or not.

## 3. Dot-call is sugar

`x.f(y)` is `f(x, y)`, for any function `f` whose first parameter accepts
`x`. There are no methods, receivers, or `self`. A written receiver is marked
with `mut`, for a value and a pointer alike (mutation.md section 4):

```
mut arr.push(mut allocator, x)  // push(&mut arr, mut allocator, x)
mut p.rename("a")         // rename(mut p, "a"), p a *mut pointer
(own f).close()           // close(own f)
arr.len()                 // len(arr)
```

Resolution is by name, then by the first parameter's type when the module
has several functions of that name (section 1). The receiver picks in a
dot-call and the first argument picks in a plain call: `app.destroy()` and
`destroy(&mut app)` both call the `destroy` declared for `App`. A `String`
finds a function declared for `Str`, and a `[N]T` one declared for `Slice`.

Both spellings are legal and mean the same thing; the dot-call is the
preferred one wherever the call has a receiver. Write `mut r.pending.clear()`
rather than `clear(&mut r.pending)`. The plain form is for functions whose
first argument is not the thing acted on, `area(w, h)`, `fmt(mut allocator, ...)`.

## 3b. Functions declared on a type, and constructor calls

`fn Type.name(...)` declares a function on a type of this module. Its name
lives under the type: `Point.zero` is not reachable as `zero(...)`, as
`geom::zero(...)` or as `p.zero()`, only as `Point.zero(...)`
(`geom::Point.zero(...)` from another module), so every call names the type it
makes, and one module can hold `Arena.create` and `Heap.create`. Without a
call, `Point.zero` is the function's address, as a plain function's name is. It makes the
type: its result is `Point`, `?Point` or `Point | E`. A generic type's
function takes the type parameters itself, `fn Box.of[T](v: T) -> Box[T]`.

```
pub struct Point { pub x: int, pub y: int }
pub fn Point.zero() -> Point { return Point(x = 0, y = 0) }
pub fn Point.parse(s: Str) -> Point | BadPoint { ... }
fn sum(p: Point) -> int { return p.x + p.y }   // works on a Point: plain, p.sum()
```

### The constructor: `fn Type(...)`

A function named as a type of this module is that type's constructor. Once a module declares it, every
`Type(...)` calls it, with the arguments in order or by name. `Type.with_fields(...)` builds the struct from
its fields. Every struct has it, and a type with no constructor reads `Type(...)` as `Type.with_fields(...)`:

```
pub struct Vec3 { pub x: f32, pub y: f32, pub z: f32 }
pub fn Vec3(x: f32, y: f32, z: f32) -> Vec3 { return Vec3.with_fields(x = x, y = y, z = z) }
let up = Vec3(0.0, 1.0, 0.0)              // the constructor; geom::Vec3(0.0, 1.0, 0.0) from another module
let same = Vec3(x = 0.0, y = 1.0, z = 0.0)   // the constructor too, its parameters by name
pub fn Style(size: f32 = 14.0, weight: int = 400) -> Style { ... }
let heavy = Style(weight = 700)           // every parameter has a default: Style() takes them all
fn Pair[A, B](first: A, second: B) -> Pair[A, B] { ... }
let typed: Pair[f32, u8] = Pair(1.5, 2)   // the arguments infer A and B, after the expected type
let written = Pair[f32, u8](1.5, 2)       // or the type arguments are written
struct Plain { count: int }
let plain = Plain(count = 3)              // no fn Plain: the same as Plain.with_fields(count = 3)
```

- A type has one, declared in its module. Like any function it is private unless `pub`, takes defaults and
  named arguments, and may return `T`, `?T` or `T | E`.
- `Type.with_fields(...)` names every field and never calls the constructor. The constructor's own body builds
  its result with it. From another module it needs every field `pub`, as a literal does.
- `with_fields` is built in and cannot be declared: `with_fields is built in: Yard.with_fields(field = value,
  ...) builds a Yard from its fields; name this function something else`.
- A type with no constructor keeps `a Point literal names every field: Point(field = value); for Point(a, b)
  its module declares a constructor, fn Point(...) -> Point`.
- The other ways to make a `T` keep a name: `fn Vec3.splat(value: f32) -> Vec3`.

| message | when |
|---|---|
| `fn Inch returns Foot: a type's constructor makes one, it returns Inch, ?Inch or Inch | E` | the result is another type |
| `fn Missing: Missing is not a type declared in this module; ...` | no such type here |
| `fn Foot already declared: a type has one constructor; ...` | a second one |
| `the constructor fn Shut is private to module shapes` | called from another module without `pub` |
| `Mile(...) inside fn Mile calls fn Mile again: Mile.with_fields(...) builds the value from its fields` | the constructor's body wrote `Mile(count = count)` |
| `Span has no parameter end: Span(...) calls fn Span; Span.with_fields(end = ...) sets the fields` | a field name where the constructor has no such parameter |

A plain function that makes a type of its own module is an error: `fn zero() ->
Point` next to `Point` must be `fn Point.zero()`. A function of a value stays
plain: one whose first parameter is a struct, enum, container or `Str` (or a
pointer to one; an allocator does not count), or that takes a `Point` anywhere,
`fn lerp(t: f32, a: Point, b: Point) -> Point`. A hook implementation can also be a plain function.

The checker decides that case only. With a value in front it cannot tell a method,
`text.split_once(sep) -> ?Cut`, from a constructor, `fn parse_key(text: Str) -> Key`:
of 1,918 plain functions that return a type of their module (std and eleven
programs), every stricter rule tried broke methods, 297 declarations for the
mildest. So the rest is guidance, not a check: a function that makes a value is
declared on the type, `fn Key.parse(text: Str)`, `fn Highlighter.make(path: Str)`,
and the call names what it makes; a function that works on its first parameter
stays plain.

| message | when |
|---|---|
| `origin returns Point, a type of this module: declare it on the type, fn Point.origin(...), and call it as Point.origin(...), ...` | a plain function makes its module's type |
| `fn P.sum returns int: a function declared on a type makes one, ...` | the result is not the type |
| `fn Q.make: Q is not a type declared in this module; ...` | the type is another module's, or none |
| `a function is declared on a type in that type's module: fn Type.name(...), with no module in front` | `fn os.File.x()` |
| `unknown function zero, it is declared on Point: write Point.zero(...)` | the bare name of a type function |

`Type.name(args)` calls a function declared on the type. After
`TypeName.`, a snake_case name followed by `(` is a call; a CamelCase name is
a variant, as always (`Packet.Welcome`). Casing decides, so parsing needs no
context.

```
let s = Box[Ship].of(8)                 // util::Box[Ship].of(8) from another module
let z = geom::Vec2.zero()
let b = Buffer.parse(text)              // fn parse(...) -> Buffer | ParseError
let o = #unsafe Window.from_raw(p)     // an #unsafe fn keeps its mark
```

The function is looked up in the module that declares the type, `fn Type.name` first, and
its result must be `T`, `?T` or `T | E`; it is called as an ordinary
function with exactly the arguments written (the type is not an argument).
For a generic type the type arguments written before the dot bind the type
parameters of the result: `util::Box[Ship].of(8)` is `of[Ship]`, with
`fn Box.of[T](v: T) -> Box[T]`. Written bare, `util::Box.of(8)`,
inference works as for any call (arguments, expected type). In an expression
`Name[` always opens type arguments; a struct literal names its fields in
parentheses, so the two never meet.

`Str` is declared in `std/str.pmr`, so its constructors are written like any: `Str.from_bytes(buf)`,
`Str.from_cstr(p, maxlen)`, `#unsafe Str.from_ptr(p, n)` (strings chapter, 3a; from_ptr is a `#builtin fn`).
`Array` is declared in `std/array.pmr`: `#unsafe Array[T].from_ptr(p, n)` (ffi chapter, 3b) and the `#builtin` ones below. `Map` is declared in
`std/map.pmr`: `Map.make()` is `Map has no function make in map`. `String` is declared in `std/string.pmr`.

### 2a. `#builtin fn`

A declaration with no body whose code the compiler supplies. It is allowed only in `std/` and only for names
the compiler knows. Every builtin function has one, with a doc comment (`std/core.pmr` for the free ones, the type's
module for the rest), and the compiler never instantiates it. A `#builtin struct` declares a builtin type the same way,
with no fields (`pub #builtin struct Array[T]`). Two notations exist only in these declarations: `values: ...`, any
number of printable values, and the type `#any`, a type the builtin decides itself. A few, as examples:

```
pub #builtin fn Array.with_cap[T](allocator: *mut mem::Allocator, cap: int) -> Array[T]      // Array[int].with_cap(mut allocator, 8): empty, room for 8
pub #builtin fn Array.with_len[T](allocator: *mut mem::Allocator, n: int) -> Array[T]        // Array[u8].with_len(mut allocator, n): n zeroed elements, plain T only
pub #builtin fn Map.with_cap[K, V](allocator: *mut mem::Allocator, cap: int) -> Map[K, V]    // Map[Str, int].with_cap(mut allocator, 32)
pub #builtin fn String.with_cap(allocator: *mut mem::Allocator, cap: int) -> String          // String.with_cap(mut allocator, 64)
pub #builtin fn slice[T](a: []T, from: int, to: int) -> Slice[T]        // a.slice(1, 3)
pub #builtin fn slice(s: Str, from: int, to: int) -> Str                 // s.slice(1, 3)
pub #builtin fn slice(s: String, from: int, to: int) -> Str               // in std/string.pmr
```

`a.slice(i, j)` is a bounds-checked dot-call that shares the buffer. On an `Array[T]`, a `Slice[T]` or a fixed array `[N]T` (or a pointer to one) it gives a `Slice[T]` (memory chapter, section 6). On a `Str` or a `String` it gives a `Str`. The checker rejects returning a view into a local fixed array or storing it beyond the function (memory chapter, section 6). A fixed array has no module, so it takes `x.slice(i, j)` from the compiler directly.

The type arguments are written before the dot; `Array.with_cap(mut allocator, 8)` is an error. The constructors allocate the
initial capacity in the supplied allocator and panic on a negative size.

## 3a. Index and loop overloading

Two pieces of syntax call functions you write, for a struct or enum
`T` that is not a builtin container.

```
pub #impl(op::index) fn at[T, m](t: *m Table[T], i: int) -> *m T                 // ships[i].hp, set ships[i].hp = 1
pub #impl(op::each) fn visit[T, m](t: *m Table[T], body: #block(i: int, x: *m T))   // for i, s in ships; for i, mut s in &mut ships
```

- `x[i]` means `*op::index(x, i)`, and `*op::index(&mut x, i)` when the place
  is written: the target of `set`, the operand of `&mut`, or a field or
  index reached from one of those. The result is a real place, so
  `set x[i].f += 1`, `&x[i]` and `bump(&mut x[i])` work, and `x[i][j]`
  nests. The one function serves both because its first parameter follows
  the mark, `*m T` (generics chapter, section 6): the read is its `ro`
  instance, the write its `mut` one.
- Writability is the usual one: the write calls with `&mut x`, so `x`
  must be `let mut` or a `*mut`. A pair still works: `op::index(p: *T, ...)`
  for reads and `op::index_mut(p: *mut T, ...)` for writes, the second
  preferred when both exist. A write to a type whose `op::index` takes `*T`
  and that has no `op::index_mut` is the error `T has op::index but no
  op::index_mut, so it cannot be written through [ ]`; a type with neither is
  `T cannot be indexed`.
- `for a, b in x` is `for a, b in op::each(x)`; `for a, mut b in &mut x` (a `mut` on
  the last variable, `&mut` on the container) is `op::each(&mut x)`, or
  `op::each_mut(&mut x)` for a type that declares the pair. Both are inline
  functions (blocks chapter), so the loop is expanded in place. The number
  of variables is the block's. A type without them is `cannot iterate over
  T: add #impl(op::each)`.
- These hooks have one implementation per nominal target in a module, found as
  section 3c describes.
- `Array`, `Str`, `String` and `Map` are indexed and iterated by the
  compiler as before. The grammar does not change.

## 3c. Operators call functions

A module declares an open function with a bodyless `#decl fn`. Its first type
parameter selects an implementation at compile time. Operators use declarations
in the prelude module `op`. A program can call the declaration directly.

| Written           | Means                       |
|-------------------|-----------------------------|
| `a + b` `a - b` `a * b` `a / b` `a % b` | `op::add(a, b)` `op::sub` `op::mul` `op::div` `op::rem` |
| `-a`              | `op::neg(a)`                 |
| `a == b`, `a != b` | `op::eq(a, b)`, `not op::eq(a, b)` |
| `a < b` `a <= b` `a > b` `a >= b` | `op::cmp(a, b) == Ordering.Less` and so on: `op::cmp` returns an `Ordering`, `Less`, `Equal` or `Greater` |
| `a` printed         | `core::fmt(a, w)`, which writes into the `Writer` (strings chapter, 5) |
| `a` as a Map key, or a part of one | `op::eq(a, b)` compares it and `op::hash(a) -> u64` hashes it: a key type with the one needs the other |

```
struct Vec2 { x: f64, y: f64 }
pub #impl(op::add) fn add(a: Vec2, b: Vec2) -> Vec2 { return Vec2(x = a.x + b.x, y = a.y + b.y) }
pub #impl(op::mul) fn multiply(a: Vec2, k: f64) -> Vec2 { return Vec2(x = a.x * k, y = a.y * k) }
pub #impl(op::eq) fn equals(a: Vec2, b: Vec2) -> bool { return (a.x == b.x) and (a.y == b.y) }

let c = (a + b) * 2.0              // op::mul(op::add(a, b), 2.0)
```

- The left operand decides: `2.0 * v` is `mixed types f64 and Vec2`, write
  `v * 2.0`. The right operand is whatever the function takes.
- An `op::cmp` returns the prelude's `enum Ordering { Less, Equal, Greater }`; any other result type is an error at
  the declaration. `Ordering.compare(a, b)` is the `Ordering` of two numbers, two `Str`s or two values with a pub
  `op::cmp`, so an `op::cmp` reads `return Ordering.compare(a.bytes, b.bytes)`: no subtraction, which can overflow.
- `min`, `max`, `clamp` and `sort` order a struct or enum by its `op::cmp(a: T, b: T) -> Ordering`, as `<` does:
  `max(status, Status.Warn)`. Of two values that compare equal, `min` and `max` give the first.
- A library can declare its own hook, for example
  `pub #decl fn size[T](value: T) -> int` in a module named `measure`.
  Implement it with `pub #impl(measure::size) fn length(p: Point) -> int { return p.x }`.
  Both `measure::size(point)` and `point.length()` call the implementation.
  The implementation has its ordinary function name and can be taken as a function pointer.
- Write the qualifier in every `#impl(module::name)`, including within the declaring module.
  Import aliases work. The declaration fixes the parameter and result types, including repeated
  type parameters, pointer mutability and block signatures. A declaration can use
  `#block(...)` to let each implementation supply its own list of block parameters.
- The first type parameter can occur inside the first parameter, as in
  `#decl fn first[T](xs: []T) -> T`. If it occurs only in the result,
  supply the dispatch argument explicitly, as in `json::from_json[Point](...)`.
- Lookup tries the target type's module, the calling module and the declaring module.
  A public implementation belongs to the target or hook module. A private implementation
  serves calls in its own module, including generics instantiated there. There is one
  implementation of a declaration per nominal target in a module.
- `iterator::iter(x) -> iterator::Iter[S, T]` is the convention for "x is iterable":
  `std/array` declares it for `[]T`, `std/iterator` for every `Iter`. A
  function that takes anything iterable declares an `Iter` parameter, as
  `extend` does with `src: iterator::Iter[S, T]`: where a generic function's
  parameter is an `Iter` and the argument is not, the call passes
  `iterator::iter(argument)`, and `S` and `T` come from what that returns. So
  `mut out.extend(mut allocator, xs)` and `total(grid)` need no `.iter()`.
  The receiver of a dot-call is not converted, its type is what finds the
  function: a chain is written `xs.iter().find(...)`. A type with no
  `iterator::iter` is an error at the argument: `no #impl(iterator::iter) for *Map[Str, int]`.
- `json::from_json` is selected by its successful return type instead of its first
  parameter: `pub #impl(json::from_json) fn read_point(r: *mut json::Reader, allocator: *mut mem::Allocator) -> Point | json::JsonError`.
  Call it as `json::from_json[Point](mut r, mut allocator)`, or use `json::decode[Point](mut allocator, text)` and
  `json::from_value[Point](v, mut allocator)`. A generic hook returning `Box[T] | json::JsonError`
  infers `T` from the requested `Box[int]`. Plain structs get default JSON hooks
  when no custom hook exists; see `std/json` in the standard library reference.
- A `String` can use a `Str` implementation, and an `Array[T]` or fixed array
  can use a slice implementation where the parameter accepts that conversion.
- The prelude gives `Str` its `op::eq`, so `s == "abc"` works (a `String`
  passes as a `Str`). Nothing else is
  defined by itself; a type without the function is the error `Vec2 has no
  +, add #impl(op::add)`.
- `set v += w` stays for numbers: write `set v = v + w`.
- The bitwise operators, `and`, `or` and `not` are not overloadable.

## 4. Return

`return v` transfers ownership for an own type. A function whose body ends
without `return` returns `Nothing`. The type `Never` is for `panic` and
functions that do not return; a branch of type `Never` is skipped by the
ownership join rule.

## 5. Numbers

Types: `int` and `uint` are 64-bit, plus `i8 i16 i32 i64 u8 u16 u32 u64
f32 f64`. `usize` exists for FFI only.

- Number literals are untyped and take the type the context asks for:
  `let x: u8 = 200`. A literal that does not fit is a compile error:
  `300 does not fit u8`.
- An expression made only of literals (`+ - * / % & | ^ << >> ~`, unary `-`)
  is one untyped constant. It is folded exactly, then takes the type of the
  typed value beside it or of the expected type: `10.0 * 0.69 * x` with
  `x: f32` is `6.9 * x`, and `if c then x else 0.0` is `f32`. This holds
  inside larger expressions too. The other argument of `pow atan2 hypot fmod`
  counts as the value beside it, so `2.0 * pow(x, 0.5)` is `f32`. An `if` or
  `match` whose branches are all untyped is untyped itself:
  `x + (if c then 6.0 else 0.0)` is `f32`. In an array literal the untyped
  elements take the element type the context asks for (`Array[T]`,
  `Slice[T]`, `[]T`), else that of the first typed element:
  `[-1.0, x, 0.0]` is `Array[f32]`, and `[255, 0]` passed for a `[]u8` is
  `Array[u8]`. Two typed elements of different types still need a
  conversion. A folded value
  that does not fit the type is a compile error (`600 does not fit u8`),
  never a wrap. With no context a constant is `f64` if it has a float
  literal, else `int`.
- Lossless widening is implicit: `u8` to `int`, `i32` to `i64`, `f32` to `f64`,
  and any integer to `f64` (an integer of 16 bits or fewer to `f32`). An
  `int` past 2^53 rounds to the nearest `f64`, ties to even, as the hardware
  does; `f64(x)` is the same conversion written out and checks nothing.
- Mixed arithmetic widens to the wider operand: `u8 + int` is `int`.
- A shift takes the type of its left operand; the count may be any
  integer. `1 << d` with `d: u8` is an `int`.
- A global `let` declared without a type from a number literal, or from literals,
  other such globals and arithmetic on them, is an untyped constant like the
  literal itself: it takes the type its use asks for and is folded there, so
  `math::PI` is an `f32` where an `f32` is wanted, and `WIDTH * HEIGHT` is a
  fixed array's length (structs chapter, 4). Used with no type around it, it
  has the literal's default type.
- Everything lossy is written out, in one of two ways:
  - `u8(x)`, a numeric type used like a function, is the checked
    conversion: it panics when the value does not fit, in every build, and
    truncates only with `--unchecked`. A numeric type keyword before `(` is always a
    conversion, so the grammar stays context free.
    `f32(x)` of a finite `f64` past the `f32` range panics too; NaN and
    infinity carry over. `u8(true)` is 1. Unary `-` needs a signed type:
    `-x` on an unsigned value is a compile error, `wrapping_sub(0, x)` says
    what is meant.
  - `#cast(u8, x)` converts without checking, in every build: integers keep
    their low bits, floats round toward zero, and pointers and integers turn
    into each other. It is for code that means it: hashes, fixed-point
    maths, angle wrapping.
  - `#bitcast(f32, x)` keeps the bits and changes only the type, between
    scalar types of the same size.
- Integer `+ - *` and unary `-` panic with `integer overflow` in every
  build, `--release` too, signed and unsigned alike, and wrap only with
  `--unchecked`. Code that wraps
  on purpose (hashes, random number generators, checksums) says so in every
  build with `wrapping_add(a, b)`, `wrapping_sub(a, b)` and
  `wrapping_mul(a, b)`.
- Integer division and remainder by zero always panic. `MIN / -1` wraps to
  `MIN`, and `MIN % -1` is 0.

## 5a. Evaluation order

Everything evaluates left to right, as written. The operands of an operator,
the arguments of a call (named ones in the order they are written, defaults
after them), the fields of a literal, and in `set place = value` the place
before the value.

## 6. Operators

The tiers every language agrees on have precedence: `* / %`, then `+ -`, then
`..`, then comparisons, then `and`, then `or`; left to right within a tier.
The bit operators and `orelse` mix with nothing without parentheses. Chains of
one operator are fine: `a + b + c`. Comparison chains are not: `a < b < c`
is an error.

Boolean operators are the words `and`, `or`, `not`. An operand of `and` or `or`
is a value or a comparison of two values; a comparison with arithmetic in it is
wrapped as one unit: `a == b and (i + 1 < n)`. Grammar.md, section 6.

## 7. `if` as an expression

`if c then a else b` is an expression. The block form `if c { } else { }`
is a statement. There is no other expression form of `if`, and no ternary.

An `if` statement written with `then` is a guard, with or without `else`: each
arm must leave (`return`, `break`, `continue`, or a call that never returns,
like `panic` or a `-> Never` function). Any other arm is an error: write blocks,
`if c { act() } else { other() }`, or a value, `set x = if c then a else b`.

## 8. Errors

| Message                                     | Section |
|---------------------------------------------|---------|
| `f already declared`                        | 1       |
| `alpha has a default, pass it by name`      | 2       |
| `no push for *Map[int, int]`                | 3       |
| `Opaque cannot be indexed: add #impl(op::index)` | 3a |
| `Table has op::index but no op::index_mut, so it cannot be written through [ ]` | 3a |
| `cannot iterate over Opaque: add #impl(op::each)` | 3a |
| `Vec2 has no function nope in geom`         | 3b      |
| `Vec2.len is not a constructor of Vec2: it returns f64; call it as v.len()` | 3b |
| `Str has no function nope in str`       | 3b      |
| `Map has no constructor functions`          | 3b      |
| `Vec2 has no +, add #impl(op::add)`               | 3c      |
| `Point has no ==, add #impl(op::eq)`              | 3c      |
| `Ver has no <, add #impl(op::cmp)`                | 3c      |
| `duplicate #impl(op::add)`                   | 3c      |
| `destroy already declared for App`          | 1       |
| `no destroy for Win: destroy is declared for several types, none of them this one` | 2 |
| `destroy is declared for several types: write the type in front, App.destroy` | 9 |
| `300 does not fit u8`                       | 5       |
| `f64 to int loses precision: write int(value)`     | 5       |
| `mixed operators need parentheses`          | 6       |
| `each_line is an inline function and has no address` | 9 |
| `gen is generic: write a function that calls one instance` | 9 |
| `calling a *#unsafe fn requires #unsafe, write #unsafe f(1)` | 9 |
| `spawn requires a plain *fn: an #unsafe fn cannot start a thread` | 9 |
| `c_abs is an extern: a C function has no address here` | 9 |
| `the function takes 1 argument, not 2`      | 9       |
| `a call through a pointer takes positional arguments only` | 9 |
| `expected *fn(Str) -> int, found *fn(int) -> int` | 9 |

## 9. Function pointers

`*fn(params) -> R` is the address of a plain function: one that is not
inline (no `#block` parameter) or extern. A concrete `*fn` annotation can select one instance of a generic function.
A function's name used as a value is its address, bare or qualified, and
converts to the `*fn` type of its signature. The type is a scalar: it sits
in locals, fields, arrays, globals and optionals, copies freely, compares
with `==`, and holds no memory for the arena rules.

A name several functions share (section 1) says which one with the type in
front: `App.destroy`, or `ui::App.destroy` from another module.

```
fn double(x: int) -> int { return x * 2 }
fn apply(f: *fn(int) -> int, x: int) -> int { return f(x) }
struct Op { name: Str, run: *fn(int) -> int }
let TABLE: Array[Op] = [Op(name = "double", run = double), Op(name = "square", run = square)]

let f: *fn(int) -> int = double
apply(square, 7)
for op in TABLE { println(op.name, " -> ", op.run(5)) }
```

- A parameter is `[mut] [name:] type`; the name is documentation, two types
  with the same parameter types and result are the same type. An own type is
  written with its `own` as anywhere else, `*fn(own File)`, and the call writes
  `own` as for any call. A `mut` parameter is part of the type:
  `*fn(mut Band)` is the type of `fn render(mut b: Band)`, not `*fn(Band)`.
- A call through a pointer takes positional arguments only, as many as the
  type has, each checked as a call of a function with that signature: `&mut`
  and `mut` marks included.
- `obj.cb(x)` calls through a field `cb` of a `*fn` type when no function `cb`
  takes `obj`. An element is called through a binding or parentheses,
  `(fs[i])(x)`, because `xs[T](x)` is a call with type arguments.
- `*#unsafe fn(params) -> R` is a pointer the checker does not vouch for: the address of an
  `#unsafe fn`, or a C function pointer (FFI chapter, 1b). Each call through it carries the mark,
  `#unsafe f(x)` or `#unsafe obj.cb(x)`, as a call of an `#unsafe fn` does. Only this form crosses
  to C. The marks combine: `*#alloc #unsafe fn(...)`.
- A pointer widens to one with more marks, never back: a `*fn` is a `*#unsafe fn` or a
  `*#alloc fn`, and both are a `*#alloc #unsafe fn`. The same holds under `?`.
- `thread::spawn(f, arg)` takes a plain `*fn` and `web::run(state, arena, frame)` a `*#alloc fn`:
  a function's name or any value of the type.
- It is a code address, never a closure: nothing is captured, and `#block`
  stays the way to pass a piece of code with its surroundings.

## OS allocation effects and text parameters

`#alloc fn` may obtain memory from the OS, for example by creating an arena or spawning a thread.
Each call must carry `#alloc`, and its enclosing function must also be `#alloc`. A global initializer
permits these calls. Function pointers preserve the effect: `*#alloc fn(A) -> R` accepts marked
and plain functions; `*fn(A) -> R` accepts only plain functions. `*#unsafe fn` works the same way for `#unsafe`. Allocations inside an existing arena or heap
use an ordinary `*mut mem::Allocator` argument and need no OS allocation effect.

A `#text` parameter accepts a literal, interpolation, `Str` or `String` and makes its function inline.
It may be forwarded to output, `fmt`, assertions, panic or another text parameter; it cannot be
stored, returned or compared. `fn warn(message: #text) { eprintln("WARN ", message) }` streams
its pieces directly. Building a stored String requires `fmt(mut allocator, "hello ${name}")`.
