# Functions, calls, numbers

## 1. Declaration

```
fn draw(img: *Image, x: int, y: int, alpha: f32 = 1.0, loc: SourceLoc = #here) -> Result(Nothing, DrawError)
```

Parameter modes are in the type (mutation chapter): `T` by value, `*T`,
`*mut T`. An own type by value is consumed by the callee. There is no
overloading: one name, one function. The built-in containers are one
exception, and their `where` cases are not visible to user code; the `op_`
functions of section 3c are the other.

## 2. Calls

Positional arguments come first, then named ones. A parameter with a
default can only be passed by name, so adding a default never shifts
existing calls.

```
draw(img, 10, 20)
draw(img, 10, 20, alpha = 0.5)
draw(img, x = 10, y = 20)
```

Call-site marks are mandatory and are the mutation chapter's table:
`f(&mut x)`, `f(mut p)`, `f(own x)`.

`#here` evaluates to the call site's `SourceLoc` when used as a default,
which is the whole mechanism for logging and asserts.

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
mut arr.push(x)           // push(&mut arr, x)
mut p.rename("a")         // rename(mut p, "a"), p a *mut pointer
(own f).close()           // close(own f)
arr.len()                 // len(arr)
```

Resolution is by the first parameter's type, then by name. Two functions
with the same name and different first parameter types are still an
overload, and an error.

## 3b. Constructor calls

`Type.name(args)` calls a function declared next to the type. After
`TypeName.`, a snake_case name followed by `(` is a call; a CamelCase name is
a variant, as always (`Packet.Welcome`). Casing decides, so parsing needs no
context.

```
let s = Pool(Ship).make(8)              // pool::Pool(Ship).make(8) from another module
let z = geom::Vec2.zero()
let b = Buffer.parse(text)              // fn parse(...) -> Buffer or ParseError
let o = #unsafe Handle.from_raw(p)      // an #unsafe fn keeps its mark
```

The function is looked up by name in the module that declares the type, and
its result must be `T`, `?T` or `T or E`; it is called as an ordinary
function with exactly the arguments written (the type is not an argument).
For a generic type the type arguments written before the dot bind the type
parameters of the result: `pool::Pool(Ship).make(1000)` is `make[Ship]`, with
`fn make[T](cap: int) -> Pool(T)`. Written bare, `pool::Pool.make(1000)`,
inference works as for any call (arguments, expected type). The parser takes
`Name(` as type arguments only when every argument starts like a type and
`.name(` follows the closing paren; a struct literal names its fields, so the
two never meet.

`Str` is declared in `std/str.pmr`, so its constructors are written like any: `Str.from_bytes(buf)`,
`Str.from_cstr(p, maxlen)`, `#unsafe Str.from_ptr(p, n)` (strings chapter, 3a; from_ptr is a `#builtin fn`).
`Array` is declared in `std/array.pmr`: `#unsafe Array(T).from_ptr(p, n)` (ffi chapter, 3b) and the `#builtin` ones below. `Map` is declared in
`std/map.pmr`: `Map.make()` is `Map has no function make in map`. `String` is declared in `std/string.pmr`.

### 2a. `#builtin fn`

A declaration with no body whose code the compiler supplies. It is allowed only in `std/` and only for names
the compiler knows. Every builtin function has one, with a doc comment (`std/core.pmr` for the free ones, the type's
module for the rest), and the compiler never instantiates it. A `#builtin struct` declares a builtin type the same way,
with no fields (`pub #builtin struct Array[T]`). Two notations exist only in these declarations: `values: ...`, any
number of printable values, and the type `#any`, a type the builtin decides itself: the result of `ok` and `err`. A few, as examples:

```
pub #builtin fn with_cap[T](cap: int) -> Array(T)      // Array(int).with_cap(8): empty, room for 8
pub #builtin fn with_len[T](n: int) -> Array(T)        // Array(u8).with_len(n): n zeroed elements, plain T only
pub #builtin fn with_cap[K, V](cap: int) -> Map(K, V)  // Map(Str, int).with_cap(32)
pub #builtin fn with_cap(cap: int) -> String           // String.with_cap(64)
pub #builtin fn slice[T](a: *[T], from: int, to: int) -> Slice(T)        // a.slice(1, 3)
pub #builtin fn slice(s: Str, from: int, to: int) -> Str                 // s.slice(1, 3)
pub #builtin fn slice(s: String, from: int, to: int) -> Str               // in std/string.pmr
```

`slice` is a dot-call only: `a.slice(i, j)`, bounds-checked, sharing the buffer. On an `Array(T)`, a `Slice(T)` and a fixed array `[N]T` (or a pointer to one) it gives a `Slice(T)` (memory chapter, section 4a); on a `Str` or a `String` a `Str`. A view of a fixed array in a stack frame cannot outlive the function (memory chapter, section 6). A fixed array has no module, so it takes `x.slice(i, j)` from the compiler directly.

The type arguments are written before the dot; `Array.with_cap(8)` is an error. The constructors allocate in the
current arena, never grow, and panic on a negative size.

## 3a. Index and loop overloading

Two pieces of syntax call functions you write, for a struct or enum
`T` that is not a builtin container.

```
pub fn index[T](p: *Pool(T), h: Handle(T)) -> *T              // ships[h].hp
pub fn index_mut[T](p: *mut Pool(T), h: Handle(T)) -> *mut T  // set ships[h].hp = 1
pub fn each[T](p: *Pool(T), body: #block(h: Handle(T), x: *T))
pub fn each_mut[T](p: *mut Pool(T), body: #block(h: Handle(T), x: *mut T))
```

- `x[i]` means `*index(x, i)`, and `*index_mut(&mut x, i)` when the place
  is written: the target of `set`, the operand of `&mut`, or a field or
  index reached from one of those. The result is a real place, so
  `set x[i].f += 1`, `&x[i]` and `bump(&mut x[i])` work, and `x[i][j]`
  nests.
- Writability is the usual one: `index_mut` is called with `&mut x`, so `x`
  must be `let mut` or a `*mut`. A write to a type with `index` and no
  `index_mut` is the error `T has index but no index_mut, so it cannot be
  written through [ ]`; a type with neither is `T cannot be indexed`.
- `for a, b in x` is `for a, b in each(x)`; `for a, mut b in &mut x` (a `mut` on
  the last variable, `&mut` on the container) is `each_mut(&mut x)`. Both functions are inline
  functions (blocks chapter), so the loop is expanded in place. The number
  of variables is the block's. A type without them is `cannot iterate over
  T: it has no each function`.
- The functions are found like a dot-call's, with one difference: if the
  type is declared in another module, that module is tried first, so a
  module's own `index` does not hide `Pool`'s. A function in the current
  module counts only if its first parameter is the type (or a type
  parameter).
- `Array`, `Str`, `String` and `Map` are indexed and iterated by the
  compiler as before. The grammar does not change.

## 3c. Operators call functions

An operator on a struct, enum, `Str` or `Handle` calls a function of the
left operand's type, found as `index` is: in the type's module first, then in
the current module when the function's first parameter is the type.

| Written           | Means                       |
|-------------------|-----------------------------|
| `a + b` `a - b` `a * b` `a / b` `a % b` | `op_add(a, b)` `op_sub` `op_mul` `op_div` `op_rem` |
| `-a`              | `op_neg(a)`                 |
| `a == b`, `a != b` | `op_eq(a, b)`, `not op_eq(a, b)` |
| `a < b` `a <= b` `a > b` `a >= b` | `op_cmp(a, b) < 0` and so on: `op_cmp` returns an `int`, negative, zero or positive |
| `a` printed         | `op_fmt(a, w)`, which writes into the `Writer` (strings chapter, 5) |

```
struct Vec2 { x: f64, y: f64 }
pub fn op_add(a: Vec2, b: Vec2) -> Vec2 { return Vec2(x = a.x + b.x, y = a.y + b.y) }
pub fn op_mul(a: Vec2, k: f64) -> Vec2 { return Vec2(x = a.x * k, y = a.y * k) }
pub fn op_eq(a: Vec2, b: Vec2) -> bool { return (a.x == b.x) and (a.y == b.y) }

let c = (a + b) * 2.0              // op_mul(op_add(a, b), 2.0)
```

- The left operand decides: `2.0 * v` is `mixed types f64 and Vec2`, write
  `v * 2.0`. The right operand is whatever the function takes.
- `op_` names are the one place a module declares a name more than once: one
  `op_add` per type, told apart by the type of the first parameter, so one
  file holds `Vec2`, `Vec3` and their operators. `a.op_add(b)` and
  `op_add(a, b)` find the same function.
- Any `op_` name works this way, not only the operators: a library calls
  `x.op_to_json(w)` in a generic function, and each instance finds the
  function for its `T`, in the library's module or, `pub`, in the module that
  declares `T`. The first parameter may be a number type, `?T`, `Array(T)` or
  `Map(K, V)` too, one function each (`std/json` declares them for every
  number type).
- `op_from_json` is selected by its successful return type instead of its first
  parameter: `pub fn op_from_json(v: *json::Value) -> Point or json::Mismatch`.
  Call it as `op_from_json[Point](v)`, or use `json::decode[Point](text)` and
  `json::from_value[Point](v)`. A generic hook returning `Box(T) or json::Mismatch`
  infers `T` from the requested `Box(int)`. Plain structs get default JSON hooks
  when no custom hook exists; see `std/json` in the standard library reference.
- A call written out, `op_x(a)` or `a.op_x()`, also finds an `op_x` whose first
  parameter is a slice when `a` converts to one (an `Array`, a `[N]T`, a `Str`),
  and else the module's only `op_x`, whatever its first parameter. So a plain
  function may start with `op_`; `a + b` and printing still need the exact type.
- The prelude gives `Str` its `op_eq`, so `s == "abc"` works (a `String`
  passes as a `Str`), and `std/pool` gives `Handle` one. Nothing else is
  defined by itself; a type without the function is the error `Vec2 has no
  +, write op_add`.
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
  elements take the element type the context asks for (`Array(T)`,
  `Slice(T)`, `*[T]`), else that of the first typed element:
  `[-1.0, x, 0.0]` is `Array(f32)`, and `[255, 0]` passed for a `*[u8]` is
  `Array(u8)`. Two typed elements of different types still need a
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
    types of the same size.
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

## 8. Errors

| Message                                     | Section |
|---------------------------------------------|---------|
| `f already declared`                        | 1       |
| `alpha has a default, pass it by name`      | 2       |
| `no push for *Map(int, int)`                | 3       |
| `Opaque cannot be indexed: it has no index function` | 3a |
| `Table has index but no index_mut, so it cannot be written through [ ]` | 3a |
| `cannot iterate over Opaque: it has no each function` | 3a |
| `Vec2 has no function nope in geom`         | 3b      |
| `Vec2.len is not a constructor of Vec2: it returns f64; call it as v.len()` | 3b |
| `Str has no function nope in str`       | 3b      |
| `Map has no constructor functions`          | 3b      |
| `Vec2 has no +, write op_add`               | 3c      |
| `Point has no ==, write op_eq`              | 3c      |
| `Ver has no <, write op_cmp`                | 3c      |
| `op_add already declared`                   | 3c      |
| `300 does not fit u8`                       | 5       |
| `f64 to int loses precision: write int(value)`     | 5       |
| `mixed operators need parentheses`          | 6       |
| `each_line is an inline function and has no address` | 9 |
| `gen is generic: write a function that calls one instance` | 9 |
| `raw is unsafe: a call through a pointer could not carry the mark` | 9 |
| `c_abs is an extern: a C function has no address here` | 9 |
| `the function takes 1 argument, not 2`      | 9       |
| `a call through a pointer takes positional arguments only` | 9 |
| `expected *fn(Str) -> int, found *fn(int) -> int` | 9 |

## 9. Function pointers

`*fn(params) -> R` is the address of a plain function: one that is not
inline (no `#block` parameter), not generic, not `extern` and not `#unsafe`.
A function's name used as a value is its address, bare or qualified, and
converts to the `*fn` type of its signature. The type is a scalar: it sits
in locals, fields, arrays, globals and optionals, copies freely, compares
with `==`, and holds no memory for the arena rules.

```
fn double(x: int) -> int { return x * 2 }
fn apply(f: *fn(int) -> int, x: int) -> int { return f(x) }
struct Op { name: Str, run: *fn(int) -> int }
let TABLE: Array(Op) = [Op(name = "double", run = double), Op(name = "square", run = square)]

let f: *fn(int) -> int = double
apply(square, 7)
for op in TABLE { println(op.name, " -> ", op.run(5)) }
```

- A parameter is `[own|mut] [name:] type`; the name is documentation, two types
  with the same parameter types and result are the same type. An `own` or `mut`
  parameter is part of the type, and the call writes `own` as for any call:
  `*fn(mut Band)` is the type of `fn render(mut b: Band)`, not `*fn(Band)`.
- A call through a pointer takes positional arguments only, as many as the
  type has, each checked as a call of a function with that signature: `&mut`
  and `mut` marks included.
- `obj.cb(x)` calls through a field `cb` of a `*fn` type when no function `cb`
  takes `obj`. An element is called through a binding or parentheses,
  `(fs[i])(x)`, because `xs[T](x)` is a call with type arguments.
- A `*fn` does not cross an `extern` boundary (FFI chapter): callbacks stay
  unsupported. `thread::spawn(f, arg)` and `web::run(frame)` take a `*fn`: a
  function's name or any value of the type.
- It is a code address, never a closure: nothing is captured, and `#block`
  stays the way to pass a piece of code with its surroundings.
