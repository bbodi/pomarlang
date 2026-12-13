# Errors

Failure is a value. An error is a plain value of an `error` type, and a
function that can fail says so in what it returns: `T | E`, a value or an
error, or `Nothing | E` when there is no value. Both must be handled: one dropped as a
statement, or bound and never read, is an error. To explicitly discard a non-own
value, write `let _ = expr`. There is no wrapper to
build, no `try`, no exception, no unwinding.

## 1. Errors

An error is a struct declared with `error`. Each declaration has its own
type and tag. Two modules can declare errors with the same name. The
payload is optional.

```
error NotFound { path: Str }
error Permission
error BadLine { line: int }
```

An error whose payload holds an own value is declared `own error`, with the
same rule as structs.

## 2. Error sets

A named set lists errors and other sets. Merging flattens the members.
If two named sets include the same error, the combined set contains it once.

```
error IoError  = NotFound | Permission
error AppError = IoError | BadLine        // NotFound | Permission | BadLine
```

A set is an enum whose tags are the error names. It is own if any member is
own.

**Widening.** A value of an error or a set converts to any set that
contains it, with nothing written. `NotFound` is an `IoError`, `IoError` is
an `AppError`. Narrowing never happens by itself: that is a match (section
5).

## 3. `T | E` and `Nothing | E`

The `|` that joins errors into a set joins a value and an error in a type.
`T | E` holds a `T` or an `E`, never both and never neither. It is own by
what it holds, as `?T` is: `int | Bad` is a plain value, `own File | IoError`
is own. `|` binds looser than `*` and `?`, so `?own File | IoError` is an
optional file, or an error. A chain can list the errors inline.
For example, `int | NotFound | Permission` can return an integer or either
error. Each type after the first `|` must be an error or error set. Sets
flatten into their members, and each error may occur only once in an inline set.
If every type is an error, the whole chain is an error set. A function
returning `Nothing | NotFound | Permission` can fail with either error or succeed.

```
fn open(path: Str) -> own File | IoError
```

A value converts by itself. Errors are their own kind of type, so there is
nothing to confuse and nothing to wrap: an error, or a set, that widens to
`E` is the error, and a value of `T` is the value.

```
fn open(path: Str) -> own File | IoError {
    let fd = sys_open(path)
    if fd < 0 then return NotFound(path = path)   // the error, widened to IoError
    return File(fd = fd)                           // the value
}
```

`?T | E` takes a `T`, a `none` or an error as it takes them one at a time:
`return x`, `return none`, `return Denied`. Parentheses group the other way:
`?(T | E)` is an optional whose value is a `T` or an error, for an answer
that may not have come yet, and `*(T | E)` points at one.

A function that only reports failure has no value to give, so its value side
is `Nothing`: `Nothing | E`, Go's lone `error` return or Rust's `Result<(), E>`.

```
fn make_dir(path: Str) -> Nothing | DirFailed {
    if exists(path) then return                    // a bare return succeeds
    if not new_dir(path) then return DirFailed(path = path)
}                                                  // so does the end
fn main() -> Nothing | AppError { ... }            // an error prints error: and the value on stderr, exit 1
```

Reaching the end and a bare `return` are its success; `return none` is an
error, as `none` belongs to `?T`. An error converts and widens as it does to a
set: `return NotFound(path = p)` in a `Nothing | IoError` function, and `return
make_dir(p)`, a `Nothing | DirFailed`, in a `Nothing | AppError` one.

`?E` is not a failure report: it is an optional that holds an error, as
`errors.pop()` on an `Array[Bad]` gives. `orelse` runs on its `none`, and it may
be dropped.

`T | E` widens the same way: it converts to `T | F` when `F` holds `E`, so
`return open(path)` works in a function that returns `own File | AppError`.
The value side must be the same `T`.

An error that is not in `E` is `Denied is not in IoError`, and a value of
another type is the usual `expected File | IoError, found Str`.

A program's `main` takes no parameters and returns `Nothing` or `Nothing | E`.
Files checked as libraries may omit the entry point.

## 4. Taking one apart

Use `let _ = os::remove_file(tmp_path)` for best-effort cleanup. The call runs
once. A `T | E`, `Nothing | E` included, can be discarded this way when all its parts
are non-own. An owned resource still needs a consumer such as `close(own file)`.

**`orelse`** on a `T | E`: the value, or an exit. The block binds the error
and must produce a `T` or end in `return`, `break`, `continue`, or `panic`.
On a `Nothing | E` there is no value, so the block may also just go on.

```
let n = parse(s) orelse 0                          // error dropped, on purpose, visible
let n = parse(s) orelse err { log(err.line); return }
let own f = open(path) orelse return               // propagate: the error converts, widening if needed
```

**`orelse return`**, the `return` bare, hands up what failed. In a function that
returns `U | F`, `Nothing | F` included, on a `T | E`, it is `orelse err { return err }`: the
error converts to `F`, and one that is not in `F` is the usual `Denied is not in
IoError`. In a function that returns `?U`, on a `?T`, it returns `none`. In a
function that returns `Nothing`, on a `?T`, it only leaves. Otherwise there is
nothing to hand up, and it is a compile error: in `Nothing`, on a `T | E`, it
would drop the error, and in `Nothing | F`, on a `?T`, it would succeed. An
error is never dropped into a `none`, and a `none` never supplies a value, an
error or a success. To leave on purpose, write the braces: `orelse { return }`
on a `?T`, and `orelse _ { return }` on a `T | E`. The word `return` is on the
line, so `grep "orelse return"` lists every place a function leaves early;
there is no `?`.

`orelse` also works on `?T`, without a binding: `let x = maybe orelse return`.

Where a `T | E` is expected, as in `return` from a function that returns one,
the `orelse` has that type: the value converts and the fallback converts on
its own, so it may be the error. `return a orelse return b` says return twice and
is an error there.

```
fn mode(text: Str) -> Mode | Unknown {
    return Mode.parse(text) orelse Unknown(word = text)
}
```

**`if let … else e`**: both arms continue.

```
if let f = open(path) {
    serve(own f)
} else e {
    log(e)
}
```

**A `Nothing | E`** is taken apart with `orelse`, as any `T | E` is. It has no
value to bind, so `if let err = make_dir(dir)` is an error that points at
`orelse`; `if let _ = ... { } else err { }` runs both arms. Without the `else`,
`if let _ = make_dir(dir) { }` would drop the error, so it is an error too.

```
make_dir(dir) orelse return                        // hand it up, widened
make_dir(dir) orelse err { log(err) }              // handle it and go on
make_dir(dir) orelse panic("no ", dir)
if let _ = make_dir(dir) { made(dir) } else err { log(err) }
```

If the error is own, `orelse 0` and `else { }` without a binding are the
error `e not consumed, bind it`. The error must be logged, returned, or
ended with `#unsafe forget(own e)`.

## 5. Matching the error

The normal enum match, exhaustive, root written. `else` covers the rest,
which is what a widened set usually needs.

```
if e as IoError.{
    NotFound   => log(e.path)
    Permission => log("denied")
}
```

## 6. Own values across an early exit

Every exit in an `orelse` goes through the ownership rules. A live own
value at the `return` is the usual error, and the fix is written out: the
block form, which has room to consume it.

```
fn load(path: Str) -> Config | AppError {
    let own f = open(path) orelse return
    let cfg = parse(f) orelse return                           // error: f not consumed before return
    let cfg = parse(f) orelse err { close(own f); return err }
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

`#dump e` prints `e` and the same parts to stderr and has the value of `e`,
so it goes in front of any expression and the program runs as it would without
it: `let y = #dump x * 2`, `if #dump a > b {`, `f(#dump own c)`,
`set #dump xs[i] = v` (shown after the store). It takes the rest of the
expression: `a + #dump b * c` dumps `b * c`. A place keeps every rule it has
without the `#dump`: `own`, `mut` and `&` go after it, `#dump own c`. A pointer
shows what it points at, and nothing is cut at 200 bytes.

```
#dump a + sq(p.x) * 2
// t.pmr:5: a + sq(p.x) * 2 = 35
//   a = 3
//   sq(p.x) = 16
//   p.x = 4
```

`#debugger` stops the program in a debugger at that line. With none attached it
starts one on the running program, `$POMAR_DEBUGGER` (each `%d` in it is the
pid), else `gdb -p PID -ex continue`, else `lldb -p PID -o continue`, and waits
for it to attach before the trap. If none attaches, it says so and the program
goes on. On Windows it stops only in a debugger that is already attached.

## 8. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `NotFound already declared`                    | 1       |
| `BadLine is not in IoError`                    | 2       |
| `Str is not an error; use an enum for general unions` | 3 |
| `none is for ?T; to succeed in Nothing \| Denied, write a bare return or reach the end` | 3 |
| `Nothing \| Denied has no value to bind: handle the error with orelse` | 4 |
| `a value that may be an error must be handled`  | 3       |
| `e not consumed, bind it`                      | 4       |
| `Permission not handled`                       | 5       |
| `f not consumed before return`                 | 6       |

## 9. Layout

An error set is an enum: a tag and the largest payload. Tags are global
numbers, assigned per program, so widening is a copy with no tag
translation. `T | E` is a tag and the larger of the two; `Nothing | E` is a tag
and `E`, tag 0 the success, so a zeroed one has succeeded. `?E` is laid out as
any `?T`. A set with no payloads is a bare integer.
