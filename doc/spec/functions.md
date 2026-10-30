# Functions, calls, numbers

## 1. Declaration

```
fn draw(img: *Image, x: int, y: int, alpha: f32 = 1.0, loc: SourceLoc = #here) -> Result(Nothing, DrawError)
```

Parameter modes are in the type (mutation chapter): `T` by value, `*T`,
`*mut T`. An own type by value is consumed by the callee. There is no
overloading: one name, one function. The built-in containers are the
exception, and their `where` cases are not visible to user code.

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

## 3. Dot-call is sugar

`x.f(y)` is `f(x, y)`, for any function `f` whose first parameter accepts
`x`. There are no methods, receivers, or `self`. The mark stays on the
operand:

```
(&mut arr).push(x)        // push(&mut arr, x)
(mut p).rename("a")       // rename(mut p, "a")
(own f).close()           // close(own f)
arr.len()                 // len(arr)
```

Resolution is by the first parameter's type, then by name. Two functions
with the same name and different first parameter types are still an
overload, and an error.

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
  `x: f32` is `6.9 * x`, and `if c then x else 0.0` is `f32`. A folded value
  that does not fit the type is a compile error (`600 does not fit u8`),
  never a wrap. With no context a constant is `f64` if it has a float
  literal, else `int`.
- Lossless widening is implicit: `u8` to `int`, `i32` to `i64`, any
  integer to `f64` when it fits exactly, `f32` to `f64`.
- Mixed arithmetic widens to the wider operand: `u8 + int` is `int`.
- A shift takes the type of its left operand; the count may be any
  integer. `1 << d` with `d: u8` is an `int`.
- Everything lossy is written out, in one of two ways:
  - `u8(x)`, a numeric type used like a function, is the checked
    conversion: it panics in a debug build when the value does not fit, and
    truncates in `--release`. A numeric type keyword before `(` is always a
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
- Integer `+ - *` and unary `-` panic with `integer overflow` in a debug
  build, signed and unsigned alike, and wrap in `--release`. Code that wraps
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

No precedence. Mixing different binary operators without parentheses is a
syntax error: `a + b * c` is rejected, `a + (b * c)` is required. Chains of
one operator are fine: `a + b + c`. Comparison chains are not: `a < b < c`
is an error.

Boolean operators are the words `and`, `or`, `not`. They follow the same
no-mixing rule.

## 7. `if` as an expression

`if c then a else b` is an expression. The block form `if c { } else { }`
is a statement. There is no other expression form of `if`, and no ternary.

## 8. Errors

| Message                                     | Section |
|---------------------------------------------|---------|
| `f already declared`                        | 1       |
| `alpha has a default, pass it by name`      | 2       |
| `no push for *Map(int, int)`                | 3       |
| `300 does not fit u8`                       | 5       |
| `f64 to int loses precision, use #cast`     | 5       |
| `mixed operators need parentheses`          | 6       |
