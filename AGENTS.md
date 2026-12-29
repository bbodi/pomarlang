# Writing pomar as an agent

Read this before you write, port or clean up pomar code. It says how to use what pomar has over C. The
forms are in `doc/guide.md` (read it all, it is short), std in `doc/std.md`, the reasons in `doc/spec/`,
the defaults and their limits in `doc/defaults.md` (read it before a program takes outside input or ships).
This file repeats none of them. The suite keeps it under 160 lines.

The most common failure is C written in pomar syntax: int constants for a closed set, `-1` for "none",
an error message in a `Str`, a flag that must be closed by hand. It compiles, and the compiler can no
longer help. Real codebases have passed `pomar check` with no warning while declaring no enum and
comparing tags with string literals over a hundred times, or using int constants and `-1` sentinels
everywhere. Do not add to that.

## The loop

```
pomar api std/x                      # before you write a helper: std probably has it
pomar check . --deny-warnings        # done means this passes; a warning names the pomar form
pomar check . --fix                  # rewrites what a warning has one safe answer for, then checks
pomar fmt .                          # before you finish
pomar test .                         # x_test.pmr beside x.pmr, fn test_name(), like go test
pomar test . --failed                # only what failed last time; --slowest 5 lists the slowest tests
```

A warning is a finding, not noise. Fix it; do not rename things to dodge it.

## C shapes and their pomar form

Ordered by how often they turned up. Each row is a rule.

| You are about to write | Write instead |
|---|---|
| `let IDLE = 0`, `let RUNNING = 1` ..., `state: int` | `enum State { Idle, Running }`. `int(s)` is the tag when you need an order or an index |
| `state: Str` compared with `"running"` | an enum; parse the text once where it comes in (`fn State.parse(word: Str) -> ?State` with `if word == { "running" => ... }`), print it once where it goes out. Text that is only shown (a label, a message) stays a `Str` |
| `kind` field plus fields that only matter for some kinds | an enum with payloads: `enum Reply { Plan { report: Str }, Diff { added: int, removed: int } }` |
| one struct for two shapes, `-1` or `""` in the fields the other shape uses | an enum with payloads, one variant per shape: `enum Target { Line { row: int }, Span { first: int, last: int } }` |
| `if x == A { } else if x == B { } else if ...` | `if x == { A => ... B => ... else => ... }` on values, `if e as E.{ ... }` on an enum (`if own e as E.{ ... }` to consume an own enum and move its fields out): exhaustive, so a new variant is a compile error and not a silent fall-through |
| a run of `if e as E.A { ...; return x }`, `if e as E.B { ... }`, one variant each, on the same value | one `if e as E.{ A => ... B => ... }`, or `return if e as E.{ ... }` when every arm gives the result. Name the remaining variants (`A, B => ...`) rather than `else =>`, so a new one must be placed. An arm past a few lines becomes a function, so the match reads as a table. A single `if e as E.A` test stays |
| `-1`, `0`, `""` or an empty struct meaning "none" | `?T`: `fn find(..) -> ?int`, `let i = xs.index_of(x) orelse { ... }`; `if state == some(State.Running)` works on a `?State`, no helper. A literal goes in as `some(3)`, so after a field becomes `?T` each old `-1` store is an error: write `none`. A named constant or variable still converts: look for those by hand |
| a `found` flag set in a loop | `xs.contains(x)`, `contains_where`, `index_of_where`, `count_where` |
| a `let mut` that a few lines build and the rest of the function only reads: `let mut settled: u64 = 0`, a loop that sets it, then forty lines where it can still be assigned | keep the scope of a `mut` as small as the work that needs it. The build goes in a block that yields the value: `let settled = { let mut bits: u64 = 0; for flag in flags { set bits = bits \| flag }; bits }`, one statement per line. The `mut` and every helper local end with the block; outside it the name is immutable, so a reader knows nothing below changes it |
| `struct Rows { ok: bool, err: Str, ... }`, `-> bool` for success | `-> Rows \| DbError`, or `-> Nothing \| DbError` when there is no value to give. Either must be handled; a bool can be dropped |
| `error Failure { message: Str }` for everything | errors that carry data, grouped in a set: `error Changed { path: Str }`, `error ApplyError = Changed \| Git \| os::IoError`. The caller matches the error, not its text |
| a top set that lists every error of the program in one long line: `error AppError = Usage \| BadBookUrl \| NoPageList \| DecodeFailed \| os::FsError \| ...` | group by topic, then join the groups: `error InputError = Usage \| BadBookUrl`, `error PageError = NoPageList \| DecodeFailed`, `error AppError = InputError \| PageError \| os::FsError`. Keep the list: it says what the program can fail with, and `X is not in AppError` catches an error returned from the wrong layer |
| `orelse {}`, `orelse 0` on an error you did not think about | handle it, or use `let _ = expr` for an intentional best-effort operation |
| `read() orelse err { return err }` | `read() orelse return`: the bare return hands the error up, widened. A block that also cleans up binds it as `err`: `orelse err { close(own f); return err }` |
| `x orelse { continue }`, `orelse { return 0 }`, `orelse { panic("..") }`: braces around one exit or one call | `orelse continue`, `orelse return 0`, `orelse panic("..")`. The block is for two statements, or for a statement too long for the line |
| `-> Nothing or E`, `Result[T, E]`, `-> ?E` for a function that only fails, `return ok()`, `return none`, `ok(v)`, `error(e)`, `if let err = save() then return err` | errors are plain values: `-> Nothing \| E` and a bare `return` (or reach the end), `-> T \| E`, `return v`, `return e`. A `Nothing \| E` is taken with `orelse`: `save() orelse return` hands it up, `save() orelse err { log(err) }` handles it and goes on, `if let _ = save() { .. } else err { .. }` runs both arms. A `?E` is an ordinary optional |
| `if let x = f() { ...ten lines... } else { skip }`, or `let x = if let r = f() { r } else { continue }` | `let x = f() orelse continue`: the exit goes first, after the `orelse`, and the main path stays flat below it. `if let` with an `else` is for two arms of about the same size |
| a handle (`*u8`, a pid, a lock token) closed by convention | `own struct Conn { raw: *u8 }` and `fn close(c: own Conn)`; the checker makes every path close it. A deliberate leak is a `fn detach(c: own Conn)` with a comment |
| `#unsafe forget(own #alloc thread::spawn(work, job))` for a thread nobody joins | `thread::detach(own #alloc thread::spawn(work, job))`: its slot and record go back when it ends; `forget` leaks them, and after 63 the next spawn panics |
| `f(x, true, false)` | an enum (`Direction.Pull`), or name the argument: `f(x, pull = true)` |
| several bools that together are one state (`busy`, `ready`, `confirm`) | one enum: `enum Sync { Idle, Previewing, Ready, Confirming }` |
| bit flags that can be on together: `let MOD_CTRL = 2`, `mods: int`, `mods & MOD_CTRL != 0`, or one bool per flag | `enum Mod { Shift, Ctrl, Alt }` and `mods: collections::BitSet[Mod]`: `mods.has(Mod.Ctrl)`, `BitSet.of([Mod.Ctrl, Mod.Shift])`, `for flag in mods`. The smallest unsigned integer that fits (`u8` to `u64`), no allocator |
| `f(&[a, b])`, `f(&xs)`, `f([3]Str[a, b, c])`, `let s: []Str = &[2]Str[a, b]` where a read-only `[]T` is wanted | `f([a, b])`, `f(xs)`, `let s: []Str = [a, b]`: a list, an Array, a `[N]T` or a view passes as it is, with no `&` and no `[N]T` before the list. Runtime elements live in the frame, so that `[]T` cannot be returned |
| `push(&mut xs, mut allocator, x)`, `clear(&mut s)` | the dot-call: `mut xs.push(mut allocator, x)`, `mut s.clear()` |
| `a.equal(b)`, `s.as_str() == "x"` | `a == b`, `s == "x"`: `Str` and `String` compare with `==` |
| `fmt(mut allocator, n, "m ", s, "s")` | `fmt(mut allocator, "${n}m ${s}s")` |
| `if b == 47`, `push(&mut out, mut allocator, 10)` | `c'/'`, `c'\n'`; `is_digit(b)` and friends, not `b >= 48 and b <= 57` |
| `for i in 0..xs.len()` using only `xs[i]` | `for x in xs`, `for mut x in &mut xs`, `for i, x in xs` |
| `for mut slot in &mut rows { let mut row = *slot ...` over an `Array[*mut Row]`, or `(*slot).hp` | `for mut row in rows`: `row` is the loop's writable copy of the pointer, so `set row.hp = 1` and `heal(mut row)` work. Keep the `&mut` form only to store another pointer in the array: `set *slot = other` |
| a `let mut i = 0` counted by hand beside `for x in xs.iter().skip(1)` | `for i, x in xs.iter().skip(1).each_indexed()`: the place in what the chain yields, from 0. Only an array has the short `for i, x in xs`; a `#block` source (`text.lines()`) keeps the hand counter |
| a loop that only pushes each element into a new Array, even inside a block that yields the Array | `xs.iter().into_array(mut allocator)` or `m.values().into_array(mut allocator)`. For text, use `s.split_collect(mut allocator, "-")`, `s.lines_collect(mut allocator)` or `s.split_whitespace_collect(mut allocator)`. Use `s.split_iter("-")` or `s.lines_iter()` to chain more operations |
| a loop that only pushes `f(x)` into a new Array, or puts each element in a new Map under a key | `let sizes: Array[int] = xs.iter().map_into_array(mut allocator, { x => x.len() })`, `rows.iter().into_map_by(mut allocator, { row => row.name })`, on any iterator (`m.values()`, a `skip` chain); `map_indexed_into_array(mut allocator, { i, x => f(i, x) })` when the loop was a `for i, x`. The `let` says the type; a loop that also filters stays a `for` |
| a loop that only pushes `f(x)` onto an Array that already exists: `for file in sources { mut jobs.push(mut allocator, Job(path = file)) }` | `mut jobs.extend_as(mut allocator, sources, { file => Job(path = file) })`; `mut jobs.extend(mut allocator, sources)` when the element goes in as it is. Both take anything with an `iterator::iter` and any iterator (`m.values()`); so does your own function with a `src: iterator::Iter[S, T]` parameter |
| a fixed pool plus a `count` field, truncating copies into `String`s | an `Array` sized at setup, or a heap; `.len()` is the count |
| `fn wants() -> [12]Want { return [...] }`: a function that only returns a fixed table | `let WANTS: Array[Want] = [...]` at the top level: read-only static data, no call, no copy. `WANTS.iter()` and `for i, w in WANTS` take it as it is |
| `id = a * 16 + b`, a set as `"\|a\|b\|"`, `rows[6]` meaning "the refill row" | a struct or an enum payload, an `Array` or `Map`, a named field |
| `json::Value` lookups as the program's records, text re-parsed later | `json::decode[T]` into a struct at the edge; plain structs decode by themselves. A missing field fails the decode, so for files the program wrote earlier, check that older writers always wrote every field, or make that field `?T` |
| an enum that goes out as text (JSON, a log, a file) with `.name()` or a word table at every call site | `#impl(json::to_json)` and `#impl(core::fmt)` in the enum's module that write the word: `json::field`, `json::encode` and `"${x}"` then give the same bytes with no change at the call sites |
| `fn workspace_add(w: *mut Workspace)`, `make_foo`, `new_foo` | `fn add(w: *mut Workspace)` (overloads go by the first parameter's type), `fn Foo(..)` or `fn Foo.make(..)` |
| a plain function that makes a value and compiles because a `Str`, a container or another struct comes first: `fn parse_key(text: Str) -> Key`, `fn new(path: Str) -> Highlighter`, `fn from_array(values: []f32) -> Sh3` | on the type, so the call names what it makes: `fn Key.parse(text: Str)`, `fn Highlighter.make(path: Str)`, `fn Sh3.from_array(..)`. The checker forces this only when no parameter is a value; past that it is your call. A function that works on its first parameter stays plain: `text.split_once(sep)`, `arena.allocator()` |
| `#cast(f64, n)`, `#cast(f32, n)` of an integer | `f64(n)` or nothing (widening is implicit), `f32(n)`: the same conversion, unchecked either way |
| `#cast(*u8, 0)`, `mem::null[T]()`, `mem::is_null(p)`, a `*T` that C may leave NULL | `?*T`: `none`, `p == none`, `let p = c_open(..) orelse return ...`. It is the pointer itself, so it costs nothing and an extern takes and returns it |
| `import "std/mem"`, an import kept "just in case" | nothing: `mem::` works in every file with no import, and an import nothing names is a warning: delete it. `pomar check .` checks every module of the folder, imported or not, so never write a stub `main.pmr` that imports modules to get them checked |
| a `Map` or `Set` keyed by outside input (headers, JSON members, user names) | `collections::SecureMap`, or `collections::BTreeMap` for sorted keys: chosen keys can collide in the builtin hash and make it slow |
| an `Array` of slots plus a generation or a free list, an index kept as an id | `collections::SlotMap[T]`: `insert` returns a `SlotKey`, and a key whose value was removed finds nothing |
| a temp file and a `rename`, a scratch folder deleted by hand | `os::write_file_atomic(mut allocator, path, bytes)`; `os::TempDir.create(mut allocator)`, which every path ends with `os::remove` or `os::keep` |
| a test that loops over random or hand-listed inputs of a parser, a codec or a round trip | `prop::check` (`std/prop`): it generates the input and shrinks a failure; pin that failure with `prop::replay` |
| a helper next to a std function: sort, digit test, pid, path base | the std function. `pomar api std/x \| grep word` finds it |

## Memory

Structure arenas and heaps by lifetime:

- One arena per lifetime, made in `main` with a `name`: setup (never reset), a frame or a request
  (`free_all` at the end of each), a worker's scratch. A heap only for data freed one by one.
- Scratch inside a cycle: `let own t = mut arena.temp_begin()` ... `mem::temp_end(own t)`.
- A function takes the allocator it allocates from as a parameter. Never keep an allocator in a struct
  or a global to avoid passing it.
- A result that outlives a `temp_end` or a `free_all` goes to a longer-lived allocator, passed separately.
- A loop that allocates into a long-lived arena with no reset is a leak; give it a cycle arena.
- Size caps for the largest supported input and concurrent work. Check headroom on representative runs with
  `POMAR_MEMREPORT=1`. A small run gives no basis for shrinking a cap.

## State and layout

- Program state lives in a struct passed by `*mut`. A `#unsafe let mut` global is for what has no other
  home; each one needs a comment that says why.
- Constants and types that several modules share go in one bottom module; no copies of a constant family.
- A file past ~800 lines that holds several topics becomes a folder module (`ui/ui.pmr` plus topic files).
- Functions read top to bottom in call order: `main` (or the module's entry point) first, then what it calls,
  each callee below its first caller, so a reader follows the program down the file. Types, errors and their
  hook implementations go above the code.
- A function past ~120 lines gets split where its comments already name the parts.
- A function that needs one element takes that element, not the whole app plus an index.
- Two copies of the same 30 lines become one function or one generic.

## Porting from C, Go or Rust

Keep what the code does, not how the source spelled it. Every table row above applies while porting:
a Go `const ( A = iota )` becomes an enum, a `(T, error)` return becomes `T | E`, a C `int fd` that
must be closed becomes an own struct. Rename the original's short names. Where pomar forces a change
the source did not have, say so in a one-line comment.

## Cleaning up existing pomar code

Make the code read like disciplined, professional pomar, as a skilled reader new to it expects.

- **Same behaviour, same speed.** No new features, no removed ones, no changed algorithms.
- **Allowed type changes:** the conversions in the table above, and only those: int or Str set to enum,
  sentinel to `?T`, `ok`/`err` struct to `T | E`, a handle to an own struct, bools to an enum.
- **One change per commit**, one constant family or one struct at a time, tests green before and after.
  Where the program has a golden test or an exact output, it must not change.
- **No layers for their own sake.** No wrapper, interface enum or module that adds indirection without
  removing code or a bug class.
- **Order first.** Find the biggest sources of confusion, propose the target layout and names, then move
  in small steps. Renames and moves are separate commits from logic changes.
- **Comments** only where they save a reader time: why, or the gotcha. No history, no restating the code.
- **Missing tests** come first: a `_test.pmr` that pins the behaviour you are about to touch.
  This covers other modules' `_test` files too: `pomar test .` builds the tests of what you import
  and prints their warnings.

## When pomar seems to lack something

Check `pomar api` and doc/std.md first. Before you work around a limit you expect, prove it: build the
two-line case and read the error. A guess costs code that stays. A call result goes where a pointer is
wanted, so `wants().iter()` needs no local first. If it is really missing (a thread you cannot detach, a missing
std binding), write the workaround once, mark it with a comment, and report it. Do not spread
the workaround through the program.
