# Errors

Failure is a value. A function that can fail returns `Result(T, E)`, where
`E` is an error or an error set. Every result must be matched, because
`Result` is own. There is no `try`, no exception, no unwinding.

## 1. Errors

An error is a struct declared with `error`. The name is global and declared
exactly once in the program. The payload is optional.

```
error NotFound { path: Str }
error Permission
error BadLine { line: int }
```

An error whose payload holds an own value is declared `own error`, with the
same rule as structs.

## 2. Error sets

A set lists errors and other sets. Merging flattens, and listing the same
error twice is fine: it is one global name.

```
error IoError  = NotFound | Permission
error AppError = IoError | BadLine        // NotFound | Permission | BadLine
```

A set is a union whose tags are the error names. It is own if any member is
own.

**Widening.** A value of an error or a set converts to any set that
contains it, with nothing written. `NotFound` is an `IoError`, `IoError` is
an `AppError`. Narrowing never happens by itself: that is a match (section
5).

## 3. `Result(T, E)`, written `T or E`

`Result(T, E)` is an intrinsic, always own. `T or E` is the short form: both
spellings are the same type, the way `?T` is `Maybe(T)`. `or` binds looser
than `*` and `?`, so `?own File or IoError` is `Result(?own File, IoError)`. The right
side is one error or one error set; `A or B or C` is an error, because the
set should be named: `error E = B | C`.

```
fn open(path: Str) -> own File or IoError
fn check(x: int) -> Nothing or Denied
```

A value converts to the Result by itself. Errors are their own kind of type,
so there is nothing to confuse: an error, or a set, that widens to `E`
becomes the `err` case, and a value of `T` becomes `ok`.

```
fn open(path: Str) -> own File or IoError {
    let fd = sys_open(path)
    if fd < 0 then return NotFound(path = path)   // err, widened to IoError
    return File(fd = fd)                           // ok
}
```

`ok(v)` and `err(e)` write the same thing out, bare, like `some` and `none`,
and are required in two places: `Result(Nothing, E)` has no value to write,
so `ok()` builds its success; and when `T` is itself an error type (`fn f()
-> Denied or NotFound`) both sides must be spelled, `T or E has an error on
both sides, write ok(...) or err(...)`. `?T or E` takes a `T`, a `none` or
an error as it takes them one at a time: `return x`, `return none`,
`return Denied`.

An error that is not in `E` is `Denied is not in IoError`, and a value of
another type is the usual `expected File or IoError, found Str`.

## 4. Taking a result apart

**`orelse`**: the Ok value, or an exit. The block binds the error and must
produce a `T` or end in `return`, `break`, `continue`, or `panic`.

```
let n = parse(s) orelse 0                          // error dropped, on purpose, visible
let n = parse(s) orelse e { log(e.line); return }
let own f = open(path) orelse e { return e }       // propagate: the error converts, widening if needed
```

`orelse` also works on `?T`, without a binding: `let x = maybe orelse return`.

**`if let … else e`**: both arms continue.

```
if let f = open(path) {
    serve(own f)
} else e {
    log(e)
}
```

If the error is own, `orelse 0` and `else { }` without a binding are the
error `e not consumed, bind it`. The error must be logged, returned, or
ended with `#unsafe forget(own e)`.

## 5. Matching the error

The normal union match, exhaustive, root written. `else` covers the rest,
which is what a widened set usually needs.

```
if e as IoError.{
    NotFound   { log(e.path) }
    Permission { log("denied") }
}
```

## 6. Own values across an early exit

Every exit in an `orelse` block goes through the ownership rules. A live own
value at the `return` is the usual error, and the fix is written out:

```
fn load(path: Str) -> Result(Config, AppError) {
    let own f = open(path) orelse e { return e }
    let cfg = parse(f) orelse e { return e }               // error: f not consumed
    let cfg = parse(f) orelse e { close(own f); return e }
    close(own f)
    return cfg
}
```

## 7. `panic`

`panic(msg)` ends the program and has type `Never`. It is for bugs, not for
failures the caller could handle. Bounds checks, full containers, and
`#cast` misuse panic.

`assert(cond)` and `assert(cond, msg)` panic when `cond` is false, with
`assertion failed: cond` or `msg`, then one line per part of `cond`: the two
sides of each comparison, then each name, field, call and index, in source
order. Literals, variant names, moved values (`own x`) and lent ones
(`&mut x`) are left out, and so is a part whose type does not print.

```
assert((a + b) == 12)
// t.pmr:3: panic: assertion failed: (a + b) == 12
//   a + b = 13
//   a = 1
//   b = 12
```

Each value is the one the condition saw: it is kept as it is computed, never
computed again. A `Str` prints in quotes, a value longer than 200 bytes is cut
with `…`, and a part that `and` or `or` skipped reads `b: not evaluated`.

## 8. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `NotFound already declared`                    | 1       |
| `BadLine is not in IoError`                    | 2       |
| `Denied or NotFound has an error on both sides, write ok(...) or err(...)` | 3 |
| `result not consumed`                          | 3       |
| `e not consumed, bind it`                      | 4       |
| `Permission not handled`                       | 5       |
| `f not consumed before return`                 | 6       |

## 9. Layout

An error set is a union: a tag and the largest payload. Tags are global
numbers, assigned per program, so widening is a copy with no tag
translation. `Result(T, E)` is a union of `ok: T` and `err: E`. A set with
no payloads is a bare integer.
