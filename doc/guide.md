# Writing pomarlang

A practical cheat sheet for the language as the compiler implements it. The
chapters in `doc/spec/` give the reasons; this page gives the forms.

```
make                                  # builds build/pomar, build/rt.o and build/pomar-lsp
./build/pomar build .                 # a project: the folder's one file with fn main; output named after the folder
./build/pomar run . -- args           # build and run a project
./build/pomar run file.pmr -- args    # build and run one file
./build/pomar build file.pmr -o out   # build an executable
./build/pomar check file.pmr          # only check
./build/pomar check .                 # check the whole project: every program, every module, the _test files;
                                      # folders named testdata or starting with . or _ are skipped, as in go
./build/pomar check . --watch         # check again on every save
./build/pomar check . --fix           # rewrite what a warning has one safe answer for, then check
./build/pomar audit .                 # list externs, FFI directives, #unsafe, #alloc and known C heap calls (--json, --include-std)
./build/pomar test .                  # run the tests: every module with a _test file (see Testing)
./build/pomar test file.pmr --run name -v   # one module's tests, those whose name has "name", with output
                                      # on a terminal, phase timings go to stderr; --time forces them, --quiet hides them
./build/pomar build file.pmr --release      # optimised: tinygen's C through the C compiler at -O2 (with LTO on Linux)
./build/pomar build file.pmr --release --unchecked   # and + - * wrap, u8(x) truncates: no overflow or conversion checks
./build/pomar build file.pmr --stack-trace  # panics print the call chain (on in debug already; see Panics and the call chain)
./build/pomar build file.pmr --no-stack-trace   # debug without the chain
./build/pomar build file.pmr --cc           # debug, but objects from the C compiler instead of tinygen
./build/pomar build file.pmr --cc=clang     # pick the C compiler (default: $CC, else cc)
./build/pomar build file.pmr --emit-c       # also keep the generated C file
./build/pomar build file.pmr --time-trace t.json   # where the compile time goes: a Chrome trace, for ui.perfetto.dev or speedscope
./build/pomar build file.pmr --flag profile # build::flag("profile") is true, see Build constants
./build/pomar run file.pmr --target wasm   # wasm32, run under node; builds with clang and wasm-ld, or zig
./build/pomar build file.pmr --target wasm -o prog.wasm
./build/pomar build file.pmr --target web -o out/   # a page: out/index.html, out/pomar.js, out/file.wasm
./build/pomar build file.pmr --target web --preload data/   # also fetch data/ for std/os before main
./build/pomar run file.pmr --target web    # builds file-web/ and says how to serve it
./build/pomar build file.pmr --target macos-arm64   # another machine: zig cc compiles the runtime and links
./build/pomar run file.pmr --target linux-arm64     # runs under qemu-aarch64 (windows-x64 under wine)
./build/pomar fmt .                   # format in place, see Formatting
./build/pomar api std/os              # a module's pub surface, see Doc comments and pomar api
```

`--target` takes linux-x64, linux-arm64, macos-x64, macos-arm64, windows-x64, android-arm64 and android-x64 (doc/android.md) too.
tinygen writes the objects for that machine, and `zig cc` (on PATH) compiles the runtime and `#c_source` files and links,
so no SDK is needed for programs that only use libc. The runtime is compiled once per target and cached in `~/.cache/pomar`.
`#library` names and `only =` follow the target; any library other than libc must exist for the target, and `--cc=name`
replaces zig with your own cross compiler. Naming this machine builds as if `--target` were not given.
Windows programs use MinGW's C library (zig's UCRT), take arguments and paths as UTF-8, and write `\n` as is. A glibc arm64
program needs an aarch64 sysroot under qemu (`QEMU_LD_PREFIX`).

## Names and lines

- `CamelCase` is a type or a variant. `snake_case` is a value, function, field
  or module. A name with no lowercase letter and at least two capital letters is a value, for constants (`MAX`, `KEY_F1`, `GL_TRIANGLES`). Digits and underscores do not count as letters, so `T`, `F1`, `V2`, `A4` are type names (type parameters, variants).
- Use descriptive names for fields, globals, public parameters and locals in functions over 20 statements. In those places the compiler warns about names of one or two letters, with exceptions for coordinates, units, common abbreviations such as `dt uv ip tx rx`, and indexed names such as `p0 v1 a2`. A trailing underscore draws a warning even in a short function. Extern bindings keep C’s spellings.
- Numeric types are lowercase: `int` (64-bit), `uint`, `i8 i16 i32 i64`, `u8 u16 u32 u64`, `f32 f64`, `bool`. Other builtin types:
  `Str`, `String`, `Array[T]`, `Slice[T]`, `Map[K, V]`, `Maybe[T]` (written `?T`), `T | E` (a value or an error), `*fn(T) -> R`, `Nothing`, `Never`.
- A newline ends a statement; inside `( )` and `[ ]` newlines are spaces. A line starting with `.name` (a chain, one call a line)
  or `then` (after a long `if`) continues the one above; break binary operators at the end of the previous line. A statement that
  leaves a value unused (`f(x)` returning `int`, `xs.pop()`, `- b`, `a == b`) is an error: bind it, or write `let _ = expr` to discard it. `;` also separates statements.
- `//` comments only.
- `"hello ${name}, ${n + 1} left"` is an interpolated `#text` template for `println`, `fmt`, `assert`, `panic` and `#text`
  parameters (`log::warn("retry ${i}")`); to keep a `String`, pass it to `fmt(mut allocator, "...")`. Only `${` is special; `\${` writes it.
- `"""..."""` is a raw string: verbatim, no escapes, no `${`, may span lines (no newline right after the opening
  quotes). A closing `"""` alone on its line takes its indentation off every line. Shaders are written so.

An unknown name gets the closest one in scope of its kind, `unknown type Playr, did you mean Player?`, also
after a module name (`path::jion`), after a dot (`s.bytes()`, did you mean `as_bytes`) and for the
module name itself; two swapped letters are one edit. The first error of a line is the one to fix: a value
whose type failed reports nothing further, and an error shows the fix on the code as written, `write
add(&mut inv)`. A habit from another language is reported with the form to write and taken as that form, so
the type errors come in the same run: a write without `set`, `x?`, `x as f64`, `&&`, `||`, `!`, and a C-style
`if (c) return` or `else return`, a variant written `Bad(line: int)` and a block written `{ a, b -> ... }`. `match`,
`switch`, `while let`, `impl`, tuples, `Point{x: 1}`, a block after the call's parentheses and `s.to_int()` are named with
what to write instead. C shapes that compile are warnings naming the pomar form: constants counting 0, 1, 2 (an enum), one
value compared with three constants (`if x == { }`), a bare `true` argument, `push(&mut xs, ..)`, `while true`, a needless
`#cast` or `.as_str()`, an import nothing names, a private function, type, error, global or extern nothing names, a local or a
parameter nothing reads (`_` or a name starting with `_` marks one unused on purpose), a parameter named like an import its function also names. `--deny-warnings` makes a warning fail the command. AGENTS.md lists the shapes the compiler cannot see.

## Operators

- Precedence is C's: `* / %`, then `+ -`, then `..` / `..=`, then comparisons, then `and`, then `or`. The bit operators
  `& | ^ << >>` and `orelse` mix with no other operator without parentheses (`a & b | c`, `a + b & 1` are errors), and a
  chain of comparisons `a < b < c` is an error. A side of `and`/`or` with arithmetic in it goes in parentheses as a whole:
  `a == b and (i + 1 < n)`. `not` takes one operand: `not done`, `not (a == b)`, `not a and b`; `not a == b` is an error.
- `and or not` for booleans. `& | ^ << >> ~` for bits. Enums without payloads and `Str`
  compare with `==`. `Str` also supports `< <= > >=`, comparing bytes lexicographically.
  Optionals compare with `none`, `some(v)` or another `?T`, as in Rust, by `T`'s own `==` (an `op::eq` included); a bare `o == v` is an error, so a field that becomes `?T` cannot leave an `o == 0` always false. On a struct or enum an operator calls the type's function:
  `a + b` is `op::add(a, b)`, `-a` is `op::neg(a)`, `a == b` is `op::eq(a, b)`, `a < b` reads
  `op::cmp(a, b)` (also `op::sub op::mul op::div op::rem`). An `op::cmp` returns an `Ordering`, Rust's: `Less`, `Equal`
  or `Greater`; `Ordering.compare(a.bytes, b.bytes)` is the one of two numbers, `Str`s or values with a pub `op::cmp`.
  `min`, `max`, `clamp` and `sort` order a type by the same `op::cmp`: `max(status, Status.Warn)`. The left operand's type decides, and
  a module may declare one `op::add` per type:

  ```
  struct V2 { x: f64, y: f64 }
  #impl(op::add) fn add(a: V2, b: V2) -> V2 { return V2(x = a.x + b.x, y = a.y + b.y) }
  #impl(op::mul) fn multiply(a: V2, k: f64) -> V2 { return V2(x = a.x * k, y = a.y * k) }
  let c = (a + b) * 2.0
  ```

  Any module can publish a bodyless `pub #decl fn size[T](x: T) -> int`. Implement it
  with `#impl(module::size) fn length(x: MyType) -> int { ... }`. The compiler checks
  the signature at the implementation. A direct call to `module::size(x)` selects it
  using the first parameter, or an explicit type argument when the result carries the key.
  Use `pomar api std/op` to list the operator and container hooks.
- Number literals (`1_000_000`, `0xFF_FF`: a `_` between two digits groups them) take the type the context asks for: `let x: u8 = 200`.
  `u8 + 100` stays `u8`. Literals joined by operators (`2 * 3`, `10.0 * 0.69`, `(c'h' << 24) | c'd'`)
  fold into one constant that takes the type of what it meets (a `u8` with a char literal and no context, as `c'h'` alone), and must fit: `2.0 * pow(x, 0.5)`,
  `x + (if c then 1.0 else 0.0)` and `[-1.0, x]` stay `f32` for `x: f32`. Lossless widening is implicit (`u8` to
  `int`, any int to `f64`, `f32` to `f64`); everything else is written out.
- `+ - *` on integers panic on overflow, in `--release` too; only `--unchecked` makes them wrap. Hashes and random
  generators wrap on purpose with `wrapping_add(a, b)`, `wrapping_sub`, `wrapping_mul` in every build. Division by zero always panics.
- Lossy conversions: `u8(x)` converts and panics when `x` does not fit (truncates with `--unchecked`); `#cast(u8, x)` keeps
  the low bits on purpose in every build (hashes, fixed-point maths); `#bitcast(f32, x)` reinterprets the bits.

## Bindings and mutation

```
let x = 1                 // read-only, deeply: nothing reachable through x can be written
let mut y = 2             // writable, while it changes: one never changed is an error, one read 5+ statements past its last change a warning
set y = y + 1             // every write is a set
set y += 1                // += -= *= /=
let LIMIT = 10            // at the top of a module, a global; made of literals it is untyped, like them
let AREA = LIMIT * 4      // also a constant: it sizes a fixed array, [AREA]u8
let TABLE = [seven(), 8]  // a compile-time constant: a call is fine when the compiler can run it
#unsafe let mut hits = 0  // a global that changes; every write says so: #unsafe set hits += 1
```

A global `let` is read-only like any `let`. One that changes is `#unsafe let mut`, and each write to it is marked too:
`#unsafe set hits += 1`, `push(#unsafe &mut log, mut allocator, x)`, `#unsafe mut log.push(mut allocator, x)`. Reads need no mark, and a `*mut` kept in a global reads as a `*T`; `*(#unsafe &mut pool)` reads it as the `*mut` it is. So a call with no `&mut` or `mut` changes nothing, globals included, and `grep -n "#unsafe set\|#unsafe &mut\|#unsafe mut"` lists every global write (a bare `#unsafe` also finds the C calls). Prefer state in a struct passed by `*mut`; the mark is for what has no other home.

A global is a compile-time constant, data in the program: no code runs before `main`. Its initializer is made of
literals, other `let` globals, operators, casts, struct, enum and list literals, and calls of functions that only
`let`, `if` and `return` over those. Anything else is an error, and so is a module-level `let _ = expr`. What needs
an allocator or the OS starts empty (`[]`, `none`, `""`) and is set in `main`.

Parameters are read-only. A `*mut T` parameter lets the function write through it. A `mut` parameter is the function's own
writable copy of a plain value (`fn render(mut b: Band)`), called `render(mut b)` when the copy contains a writable pointer
or slice; a fresh value passes directly. An `own` parameter takes an own value, writable too, handed over with `own` (`close(own f)`).
A builder step taking `mut d: Div` and returning `Div` chains plainly: `div::div(mut c).column().p(16.0)`.

Pattern bindings are read-only like `let`. Write `mut` to write through them:
`if let mut p = get_ptr(&mut m, k)`, `for mut p in &mut arr`, `for mut row in rows` over an `Array[*mut Row]`, `{ mut a => ... }`.
`if let mut s = &mut slot { set s.hp = 1 }` (or a `*mut ?T` value) binds a `*mut T` into the optional's payload. A `*T` is never null: a pointer that may be absent is a `?*T`, which is the pointer itself (`none` is C's NULL, also in an extern), and `&x` passes where one is taken.

## Calls

```
fn area(w: int, h: int) -> int { return w * h }
area(2, 3)  area(w = 2, h = 3)  area(2, h = 3)   // positional first, then named, on any function
fn greet(allocator: *mut mem::Allocator, name: Str, greeting: Str = "hi") -> String { return fmt(mut allocator, greeting, " ", name) }
greet(mut allocator, "bob")  greet(mut allocator, "bob", greeting = "hello")   // a parameter with a default is passed by name only
```

A variable or parameter may share a function's name until that function is called in scope: then the error is at the
variable (`word hides the function word, which line 7 calls`). `let total = total(xs)` is fine: the call comes first.

## Pointers and call-site marks

```
fn bump(p: *mut Point) { set p.x += 1 }
fn show(p: *Point) -> int { return p.x }

bump(&mut pt)        // &mut takes the address: pt must be let mut
show(pt)             // *T parameters take the address implicitly, no mark
let mut q = &mut pt
bump(mut q)          // passing an existing *mut pointer on needs mut
close(own f)         // handing over an own value needs own
mut arr.push(mut allocator, 4)  // dot-call: x.f(a) is f(x, a); mut marks x: &mut arr, or mut p for a *mut pointer p
p.f(a)                           // p: *T where f takes a plain copyable T (also *Str, *String): the receiver is dereferenced
Box[Ship].of(8)      // constructor call: fn Box.of in the type's module, result T, ?T or T | E;
                     // util::Box[Ship].of(8) binds T = Ship. Camel after the dot is a variant
```

Fields and indexes auto-dereference: `p.x`, `arr[i]` through `*Array[T]` or `[]T`.

Prefer the dot-call when a call has a receiver: write `mut r.pending.clear()`, not `clear(&mut r.pending)`, and `buf.len()`,
not `len(buf)`. The value acted on comes first with `mut` in front, reading left to right: what, then what happens to it.
The plain form is for functions without a natural receiver: `area(2, 3)`, `fmt(mut allocator, ...)`.

Functions of a module share a name when their first parameters are of different named types: `destroy(ui: *mut Ctx)`
and `destroy(app: *mut App)`. The receiver picks, `mut app.destroy()`, or the first argument of a plain call,
`destroy(&mut ui)`. As a value the type in front says which: `let f = App.destroy`. `T` and `?T` are different types
here, so `word(state: State)` and `word(state: ?State)` live side by side.

A function that only reads the elements of an array takes `[]T`, one that writes elements but keeps the length takes
`[]mut T`, and one that changes the length or capacity (`push`, `pop`, `clear`, `resize`) takes `*mut Array[T]`.
`[]T` is another spelling of `Slice[T]` and `[]mut T` of `Slice[T, mut]`, see Slices below. The one that writes
declares the parameter `mut`: `fn fill(mut xs: []mut T, x: T)`.

## Structs, enums, errors

```
struct Point { x: int, y: int }
let p = Point(x = 1, y = 2)           // every field named, no defaults
pub struct Ship { pub hp: int, name: Str }   // fields are private to their module unless pub:
                                      // other modules read and write hp; name is invisible to them, and
                                      // Ship(...) from another module needs every field pub (use a function)
pub fn Ship.make(name: Str) -> Ship { return Ship(hp = 100, name = name) }   // declared on the type: it makes one
let sh = space::Ship.make("Nova")     // called through the type, never make(...) or space::make(...), so the call names what it makes. A function that makes a value goes on the type also where a plain one compiles: Key.parse(text), not parse_key(text); one that works on its first parameter stays plain: text.split_once(sep)
pub fn Point(x: int, y: int) -> Point { return Point.with_fields(x = x, y = y) }   // fn Type(...): the type's one constructor
let q = Point(1, 2)                   // every Point(...) now calls it, also Point(x = 1, y = 2); T.with_fields(...) sets the fields

enum Shape { Empty, Circle: f64, Rect { w: f64, h: f64 } }  // s == Shape.Empty tests the tag; #tag(s) is any value's
let s = Shape.Rect(w = 2.0, h = 3.0)  // the enum name is always written
let c = Shape.Circle(1.5)             // a single payload is positional, read as .value
enum Color { Red, Green, Blue }       // one byte (up to 256 variants); int(c) is the tag, 0 for Red; Color(n) the variant with tag n, panics past Blue
let names = [#enum_count(Color)]Str(fill = "")   // #enum_count(T): T's number of variants, a constant (3), payloads or not

if s as Shape.{                        // exhaustive; s is narrowed in each arm (write if own s as ... to consume an own enum)
    Empty  => println("empty")         // Rust's match arms: name => one statement, with no comma at the end of a line,
    Circle => println("r = ", s.value) // or name => { statements }. Braces after a name are never a constructor
    Rect   => { let area = s.w * s.h; println(area) }
}
if s as Shape.Rect { ... } else { ... }
if s as Shape.{ Empty => ..., Circle, Rect => ... }   // one arm, several variants: s stays a Shape there; a comma parts arms on one line; else => goes last
if s as Shape.Rect then return s.w     // then takes one statement; as a statement each arm leaves (return, break, continue, panic): on every if
let name = if s as Shape.Circle then "circle" else "rect"   // and every if is a value with then and else
let bg = { let mut c = base; if hot { set c = lit }; c }  // a block where a value goes runs on the spot; its last expression (an if with an else, a match) is the value
let n = if let v = o then v else e { -1 }           // else follows, with the error bound as ever
if (s as Shape.Circle) and s.value > 1.0 { ... }      // a guard after and sees the narrowed s; false runs the else
if let k = o.kind as Kind.Mesh { k.value }          // only a local narrows: a field, an element, a call's result or *p is read once into k, the if's own local; also if let k = poll() as Event.{ ... }, and if let own k for an own value
assert((o.kind as Kind.Mesh) and not(s as Shape.Rect)) // elsewhere x as V is a bool tag test on any value; it narrows nothing; beside another operator it takes parentheses
if let v = o and v > 0 then return v                 // the same for if let; no guard on an own value
if ch == {                                           // on values: literals, constants, ranges, payload-free variants
    c'+', c'-'  => op(ch)                            // compared with ==, top to bottom; a case written twice is an error
    c'0'..=c'9' => digit(ch)                         // a..b leaves b out, a..=b takes it
    else        => other(ch)                         // else goes last; it is left out exactly when the cases
}                                                    // cover every value: true and false, or every variant

error NotFound { path: Str }
error Permission
error IoError = NotFound | Permission  // sets flatten and widen by themselves
fn read_size(p: Str) -> int | NotFound | Permission { ... }   // inline set of possible errors
fn open(p: Str) -> own File | IoError { ... return Permission ... return f }   // an error or a value converts by itself
fn check(x: int) -> Nothing | IoError { ... }   // only fails: Rust's Result<(), E>; the end or a bare return succeeds
fn main() -> Nothing | IoError { ... }          // main may too: an error prints error: and the value on stderr, exit 1

let own f = open(p) orelse return            // value, or leave: a bare return hands the error up, widened to the function's set (a none where both are ?T)
let n = read(&mut f) orelse err { close(own f); return err }   // with an own value in hand, every early return consumes it first: the block binds the error
let n = parse_int(s) orelse 0                // or a fallback value
let n = parse_int(s) orelse panic("not a number")   // one exit or one call stands bare; a one-line { } around it is a warning
return find(key) orelse Missing(key = key)   // where a T | E is wanted the fallback may be the error; not orelse return Missing(..)
if let f = open(p) { ... } else e { ... }    // both arms continue
check(n) orelse return                       // Nothing | E has no value: orelse hands the error up, widened
check(n) orelse err { log(err) }             // or handles it and goes on; if let err = check(n) is an error, there is nothing to bind
if let _ = check(n) { ... } else err { ... } // both arms continue
let _ = os::remove_file(tmp_path)            // best-effort cleanup
let v = pv orelse return                     // pv: *?T or *mut ?T borrows the payload: v is a *T or *mut T, nothing is copied
let maybe: ?int = none
let v: ?int = some(3)                 // a literal says some(..): a bare 3 or "" is an error, so an old -1 or "" sentinel cannot stay a value
set slot = n                          // a T value converts to ?T by itself
if state == some(State.Running) { }   // a ?T compares with none, some(v) or another ?T, not a bare value; none equals none
```

## Fixed-size arrays

```
let a = [3]int[1, 2, 3]       // [N]T: N values stored inline, copied like a struct
let z = [64]int(fill = 0)     // every element set to the value
let g: [3]int = [4, 5, 6]     // an untyped list fits when [3]int is expected
let mut grid = [8][8]Cell(fill = Cell.Empty)     // 8 rows of 8 cells
set grid[2][3] = Cell.Wall    // bounds-checked, also in --release; needs let mut
for x in a { }                // for i, x in a; for mut p in &mut a: *mut T
fn f(p: *[32]u8) -> int { return len(p) }        // len is the constant N
fn g(p: []u8) -> int { return len(p) }           // no number: a slice, which a [N]u8 passes to too (see Slices)
let SIZE = 16                 // N: an integer literal or an ALL_CAPS constant, also mod::SIZE and #enum_count(E)
let CELLS = SIZE * SIZE       // a constant made of constants is one too
struct Board { cells: [CELLS]int }
```

No allocation, no `==`, no own elements. Element indexes past `N` panic in `--release` too; a constant one is a compile error.

A bare `[x, y]` of runtime values already is a `[N]T`, and a list takes the `[N]T` or `[]T` its place asks for. So
`[N]T[...]` is only for a place that asks for nothing: to pin the element type (`[3]u8[1, 2, 3]`), or to get a fixed
array where a list of constants would be a read-only `Array`. Where a type is wanted the check warns: drop the `[N]T`.

In `[N]T[a, b]` the `[` after the element type holds type arguments only when the literal's own `[` or `(` follows its `]`:
`[3]Pair[int, Str](fill = x)` and `[2]Pair[int, Str][p, q]` are arrays of `Pair[int, Str]`, `[3]int[1, 2, 3]` is three ints.

## Generics

```
struct Pair[A, B] { first: A, second: B }
fn larger[T](a: T, b: T) -> T { return if a > b then a else b }
fn top[T](s: *Stack[T]) -> ?T { return s.items.last() }

larger(3, 7)                       // T = int, inferred from the arguments
let p = Pair(first = 1, second = "x")   // Pair[int, Str]
let t: Tree[int] = Tree.Leaf(5)    // a written type decides too
let ships = make[Ship](1000)       // explicit type arguments, all of them, when no argument says
let p = stack::make[Pair[int, Str]](8)   // also qualified; x.f[T](y) works too
let a: Array[int] = empty()        // fn empty[T]() -> Array[T]: T only in the result, the expected type gives it
fn at[T, m](xs: *m Array[T], i: int) -> *m T { return &m xs[i] }   // m: a mutability parameter, mut or ro
let mut p = at(&mut xs, 0)         // at[int, mut]: the mark binds m, so p is a *mut int
let q = at(xs, 0)                  // at[int, ro]: q is a *int. Written out: at[int, ro](xs, 0), View[int, mut]
```

A template parameter `[T]` accepts any type. Write `[plain T]` for a copyable type or `[own T]` for a type that must be consumed. The checker verifies these constraints at the use site, then checks the body with the concrete types. An error in the body names the instance (`in get[File], instantiated here`).

A lowercase name in the brackets, `[T, m]`, is a mutability parameter: `*m T` is `*mut T` in a call whose argument
is marked (`&mut x`, `mut p`) and `*T` in one whose argument is not, so one `join(a: *m Set[A], b: *n Set[B], body:
#block(x: *m A, y: *n B))` serves `join(&mut a, &b)`, `join(&a, &b)` and `join(&mut a, &mut b)`, an instance each.
In the body `&m x` and `m p` are the address and the mark that follow `m`; a binding the body may write through is
`mut`, as ever ([generics §6](spec/generics.md)).

`#typeid(T)` is an `int` unique to the type `T` in this program, numbered from 0 in order of first use, so an `Array`
indexed by it is a type-keyed table. In a generic it is the instance's; `*T` and `*mut T` are two types ([§7](spec/generics.md)).

## Ownership

`own struct`, `own enum` and `own error` declare types that must be consumed
exactly once on every path: passed with `own x`, returned, stored, or matched
with `own`. A `T | E` is own by what it holds, as `?T` is. A plain `T | E`, `Nothing | E` included, must be handled; a `?E` is an ordinary optional.
Use `let _ = expr` to evaluate an expression once and explicitly discard its value. This requires a non-own value. A binding
of an own value is written `let own f = open(p)`, and is writable. An owned value carries the word in its type: `log: own File`, `fn close(f: own File)`,
`-> own File`. A pointer borrows it, `*File` or `*mut File`. A container is own by what it holds, `Array[own File]`, `Map[Str, own File]`,
`Map[Str, own Conn]`. `File` alone is the error `File is own, write own File`; `own int` is `int is plain, write int`.
A parameter's mode follows its type: `f: own File` is consumed, `b: Band` is a copy, `mut b: Band` a writable one,
and `own f: own File` is the error `own is on the type: write f: own File`. In a generic, `x: T` follows what `T`
turns out to be, `mut x: T` is a writable copy either way, and `x: own T` takes own types only. A leaf own value
ends with `#unsafe forget(own x)` inside the function that releases it, right
after the extern call that does the releasing.

```
if own p as Packet.{ Stream => close(own p.conn), else => {} }   // consumes an own enum; plain `if p as` borrows and cannot move fields out
if let f = own maybe_file { close(own f) }                       // consumes ?own File; plain `if let f = maybe_file` borrows
for f in consume(own files) { close(own f) }   // consume an Array of own values
for f in free(own files, mut allocator) { close(own f) }   // the same, and the buffer goes back to the allocator
for k, c in consume(own conns) { close(own c) } // a Map of own values the same way
for k, c in free(own conns, mut allocator) { close(own c) }   // the same, and the tables go back to the allocator
for f in drain(&mut files) { close(own f) } // empty it, keep the array
let old = mem::replace(&mut p.name, own new)     // take an own field out through a pointer
```

## Memory

An allocator is an explicit argument. Setup makes the arenas and heaps; ordinary functions allocate inside them and cannot ask the OS for more memory. A few C calls in std still malloc; doc/spec/memory.md lists them. Both are pomar code, in std/mem.pmr and std/heap.pmr.

```
#alloc fn main() {
    let mut assets_arena = #alloc mem::Arena.create(16 * mem::MB)
    let mut frame_arena = #alloc mem::Arena.create(4 * mem::MB, name = "frame")
    let mut assets = mut assets_arena.allocator()
    run(&mut assets, &mut frame_arena)
    mem::print_usage()
}

fn run(assets: *mut mem::Allocator, frame_arena: *mut mem::Arena) {
    let mut frame = mut frame_arena.allocator()
    let title = fmt(mut assets, "Application")
    let mut scores = Array[int].with_cap(mut assets, 100)
    mut scores.push(mut assets, 1)            // grows through assets when full: twice the capacity
    mut scores.ensure_cap(mut assets, 200)    // room for at least 200, within assets
    if not mut scores.try_push(2) { }         // never allocates: false when full
    let own before = mut frame_arena.temp_begin()
    let status = fmt(&mut frame, "${title}: ${scores.len()}")
    println(status)
    mem::temp_end(own before)                 // frees what was allocated since temp_begin
    mut frame_arena.free_all()                // frees everything in the arena
}
```

An `#alloc fn` requires `#alloc` at every call and an `#alloc` caller. Function pointers preserve the effect: `*#alloc fn()`. A global initializer cannot call one. Allocating inside an existing arena or heap does not need the effect.

`mem::Allocator` contains a handler and state. An arena or a heap is not one: `mut a.allocator()` makes its Allocator, which points at it, so keep the arena where it is while that Allocator is in use. Pass `&mut frame` for a local Allocator, `mut allocator` for a pointer. The handler is a plain function, so it cannot grow the process's memory. `mem::Arena` bumps within its cap; free it with `free_all` at cycle boundaries. An own `mem::Temp` from `temp_begin` must end with `mem::temp_end(own t)` or `mem::temp_keep(own t)` on every path. Results that survive a rewind need a different allocator.

`heap::Heap` (`heap::Heap.create`) supports individual release for data with independent lifetimes. Make it during setup and pass its Allocator to allocating calls. `xs.free(mut allocator)` releases the one buffer of an Array, a String or a Str, and the tables of a Map: there is no deep free, so free what the elements hold first. An arena ignores individual frees; in a debug build the freed bytes of an Array or a Map die there, so a pointer kept into them traps. Containers do not remember an allocator: pass their allocator to `push`, `insert_at`, `put`, `fetch_put`, `push_str`, `ensure_cap` and `free`.

`push`, `insert_at`, `push_str`, `put(mut allocator, k, v)` and `fetch_put` grow a full Array, String or Map through the allocator they take, to twice its capacity; `try_push`, `try_insert_at`, `try_push_str` and `try_put` never allocate and give false when full. A Map's `set m[k] = v` panics when a new key finds it full. Constant list literals are static data, in no allocator; clone them into an arena or a heap before mutation, and a `let mut` over one, global or local, is a check error. A write that still reaches one, through a struct field or a call result, changes static data: a later use of the same list can read the new value. `[]` is not one: it is the empty Array with no buffer, so `let mut xs: Array[int] = []` starts a local, a field or a global that is pushed to or assigned later. A run-time list literal is a fixed `[N]T` value; a global that changes in place is one too, `#unsafe let mut G = [3]int(fill = 0)`, written as `#unsafe set G[i] = x` or through `#unsafe &mut G[i]`. `clone(mut allocator, value)` makes a deep copy.

Interpolation streams directly to output and `#text` parameters. A stored String needs `fmt(mut allocator, "hello ${name}")`. `panic` and `assert` work with every arena full. `#text` parameters make a function inline and can only be forwarded to text consumers, never stored or returned.

Keep pointers alive until their last use. Use each allocator from one thread at a time.

| Where | Lifetime checks |
|---|---|
| Compiler, every build | Rejects directly escaping pointers and slices into the current frame, including through local bindings, results and aggregates. Enforces `own` consumption and pairs arena temporaries. |
| Native debug, recorded stores | Freeing or resetting tracked storage replaces recorded pointers with traps. A later access reports the store and free sites. This covers pointer fields written by deep clone and aligned recorded locals on other live threads. |
| Debug, unrecorded copies and wasm | Released bytes in tracked allocations are filled with `0xDD`. A stale read through an unrecorded copy can go undetected. |
| Release | The compiler checks still apply. The runtime omits pointer recording, trapping and dead-memory fill. |

Clone a view into a longer-lived allocator when it must survive its source. Calls can hide the origin of a pointer. See [Memory](spec/memory.md) for the full contract.

## Builtins

Every builtin type and function is declared in `std/`, with a doc comment: what it does, when it panics, what it
costs. `pomar api std/array` lists them; read the files for the rest: `std/core.pmr` (the free functions: output, math, `some`, `clone`, ...),
`std/array.pmr`, `std/map.pmr`, `std/str.pmr`, `std/string.pmr`, and `std/mem.pmr` (`mem::`). The
declarations are `#builtin`: `pub #builtin fn push[T](a: *mut Array[T], allocator: *mut mem::Allocator, x: T)` has no body, the compiler
supplies the code, and nothing builtin is ever compiled from source, so the declarations cost nothing per use.
`len(a)` and `a.len()` both work, on every type that declares `len`. The table below is only a summary.

| Containers | `push pop len cap clear get last swap_remove insert_at remove_at resize`, `mut a.ensure_cap(mut allocator, cap)` (never shrinks), `mut a.try_push(x)` (never allocates; `push_str`/`try_push_str` on a String), `a.free(mut allocator)`, `a.slice(i, j)` (a `Slice[T]`; `Slice` has no `push pop cap clear insert_at remove_at swap_remove resize`), `sort(&mut a)` for numbers, Str and types with an `op::cmp`, `sort_by(&mut a, { x, y => x < y })` by a block (heapsort, not stable); `xs.contains(x) index_of sum min_of max_of reverse` and the `_where` forms, `stable_sort`; `xs.iter()`, `m.keys()`, `m.values()` are iterators (std/iterator: `skip take each_indexed count find position nth any all contains into_array map_into_array map_indexed_into_array into_map_by`), `mut xs.extend(mut allocator, src)` appends anything with an `iterator::iter`: `&ys`, `m.values()` (see doc/std.md) |
|---|---|
| Maps | `m[k]` reads a value that must be there (else a panic), `set m[k] = v` puts it, new or not, `set m[k] += 1` and `&mut m[k]` need the key; `mut m.put(mut allocator, k, v)` (grows), `mut m.fetch_put(mut allocator, k, v) -> ?V` (grows, gives the value it replaced), `mut m.try_put(k, v) -> bool`, `get(m, k) -> ?V`, `get_ptr(&mut m, k) -> ?*mut V`, `has`, `remove`. Own values: `mut m.fetch_put(mut allocator, k, own v)` stores and gives the old value to consume (`put` and `try_put` take plain values only), `set m[k] = own v` needs a new key (else a panic), `mem::replace(&mut m[k], own v)` swaps, `for k, v in consume(own m)` empties, `for k, v in free(own m, mut allocator)` empties and gives the tables back; a plain Map's `m.free(mut allocator)` is a call |
| Strings | on `Str`, no import: `trim starts_with ends_with index_of contains count_matches split_once split lines split_whitespace join repeat replace to_upper_ascii to_lower_ascii equal_fold_ascii parse_int parse_float parse_int_base format_int byte_at`, `s.split_collect(mut allocator, sep)`, `s.lines_collect(mut allocator)`, `s.split_whitespace_collect(mut allocator)` give Arrays of views, `s.split_iter(sep)` and `s.lines_iter()` start iterator chains, `is_digit(b)` and friends on a `u8`; `equal as_str as_bytes push_str`, in place on a `mut` String `splice insert_str remove_range truncate` (UTF-8 boundaries checked); `s.ptr()` (the `*u8`), `s.len()`; a `String` takes them all as `t.trim()` |
| Output | `print println eprintln fmt panic` take values and print them in order: `println("x = ${x} of ${n}")` or `println("x = ", x, " of ", n)`; `Fixed.from(x, 3)` sets float digits, `Hex.from(n)` prints hex; a struct prints through its module's `core::fmt(x, w: *mut Writer)`, which writes into `w` with `put_str(mut w, s)` and `write(mut w, x)`; an error set prints the error it holds, through that error's `core::fmt`; `assert(cond)` or `assert(cond, msg)`: a failure lists each part of `cond` that ran, `assert((a + b) == 12)` gives `a + b = 13`, `a = 1`, `b = 12`, a Str in quotes, a long value cut at 200 bytes, `&mut x` and `own x` left out ([errors §7](spec/errors.md)) |
| Debugging | `#dump e` prints `e` and its parts to stderr as a failing `assert` does, and has `e`'s value: `let y = #dump x * 2`, `if #dump a > b {`, `f(#dump own c)`, one word to add and to remove; `#debugger` stops in a debugger at that line, starting gdb or lldb on the program when none is attached ([errors §7](spec/errors.md)) |
| Values | `some none clone forget take_value`, and `mem::replace(&mut place, x)` (a bare `replace` is the `Str` one) |
| Math | `wrapping_add wrapping_sub wrapping_mul min max abs clamp sqrt sin cos tan asin acos atan atan2 hypot floor ceil round pow exp log log2 fmod popcount ctz clz` |
| Conversions | `u8(x) i32(x) f64(x) ...` checked, unless `--unchecked` |
| Unchecked | `#cast(T, v)` (wraps, truncates, pointers) `#bitcast(T, v) #sizeof(T) #unsafe f(...) #unsafe forget(own x) #unsafe mem::move_out(p) #unsafe mem::at(p, i) #unsafe mem::alloc[T](mut allocator, n) #unsafe mem::write(p, own x) #unsafe mem::copy(d, s, n) mem::is_null(p) mem::null[T]() #unsafe Array[T].from_ptr(p, n)` |
| Str constructors | `#unsafe Str.from_ptr(p, n)`, `Str.from_bytes(b)`, `#unsafe Str.from_cstr(p, maxlen)` (below) |

## Threads and channels

`std/thread` runs a plain function of one parameter. Spawn is setup work and needs `#alloc`; an own thread ends with `join`, or `detach` when nobody waits for it.

```
let own t = #alloc thread::spawn(work, Job(id = 1))
let r = thread::join(own t)                         // a bit copy, no allocation
thread::detach(own #alloc thread::spawn(serve, job))  // runs on alone; its result is dropped, so it cannot be own
let ch = thread::Channel[Row].make(mut allocator, 64)
ch.send(row)                                       // copies bits; pointed-to memory stays shared
let r = ch.recv() orelse break
ch.try_recv(); ch.close(); ch.len()
for r in ch { }

let own results = thread::Channel[own Conn].make(mut allocator, 8)   // own messages: the channel is own too
results.send(connect(mut allocator, id))           // a call's result crosses as it is; a binding is handed over, send(own x)
let own first = results.recv() orelse break        // a received message is consumed like any own value
for result in consume(own results) { }             // ends the channel: what is left, until it is closed and empty

let STOP = thread::AtomicBool(false)               // a global flag any thread sets: STOP.store(true), STOP.load()
let done = thread::AtomicInt(0)                    // shared as *thread::AtomicInt: done.add(1), swap, compare_exchange
```

A channel of own messages is not copied: a worker's argument holds a `*thread::Channel[T]` to it. Workers receive their allocators through their arguments. There is no implicit worker arena. A message or result retains its original pointers; keep that memory alive until the receiver has finished. For bulk results, give workers a shared output buffer and send row numbers. Allocators are used by one thread at a time. A pointer into a local still requires joining within the function that owns that local. See [Threads](spec/threads.md).

## Index overloading

`x[i]` on a user struct or enum is `*op::index(x, i)`, with `&mut x` when the place is written (`set`, `&mut`, a
write through a field); `for a, b in x` is `op::each(x)`, with `&mut x` for `for a, mut b in &mut x`. You write these
functions yourself, one each, the first parameter following the mark; a pair `op::index`/`op::index_mut` and
`op::each`/`op::each_mut` on `*T` and `*mut T` works too:

```
pub #impl(op::index) fn at[T, m](t: *m Table[T], i: int) -> *m T
pub #impl(op::each) fn visit[T, m](t: *m Table[T], body: #block(i: int, x: *m T))
```

```
set ships[i].hp -= 1                                  // op::index through &mut ships
let hp = ships[i].hp                                  // op::index
for i, s in ships { }                                 // op::each, s is a *Ship
for i, mut s in &mut ships { set s.hp += 1 }          // s is a *mut Ship
```

Like `op::add`, they are found in the module that declares the type, or in the current module when it takes the type.
`Array`, `Map` and `Str` index as before; `let mut` and `*mut` decide what may be written, as everywhere.

## Str

`Str` is Go's `string`: a pointer and a length over read-only bytes. It is declared in `std/str.pmr` with no fields
(`pub #builtin struct Str`), so no program forges one: read `s.ptr()` and `s.len()`, and build one with the constructors:

```
let a = #unsafe Str.from_ptr(p, n)    // n bytes at p, no copy, no check: p must stay valid
let b = Str.from_bytes(buf)           // all of buf (an Array[u8] or a Slice[u8]), sharing its bytes
let c = Str.from_bytes(buf.slice(2, 6))   // a part of it, or of a [N]u8
let d = #unsafe Str.from_cstr(p, 256) // up to the first nul, looking at 256 bytes at most; p is a ?*u8, and none is ""
                                      // Str(ptr = p, len = n) is an error: the fields are private
let FONT = #embed("data/font.ttf")    // a Slice[u8]; Go's //go:embed as an expression: the path is relative to this .pmr
let NOTE = Str.from_bytes(#embed("note.txt"))   // text: a Str over the same bytes
```

## Array and Map

Like `Str`, `Array`, `Map` and `String` are declared with no fields, in `std/array.pmr`, `std/map.pmr` and
`std/string.pmr` (`#builtin` is allowed in `std/` only). The constructors are `Array[int].with_cap(mut allocator, 8)`,
`Array[u8].with_len(mut allocator, n)`, `Map[Str, int].with_cap(mut allocator, 32)` and `String.with_cap(mut allocator, 64)`.
A Map compares keys field by field, text by its bytes, a part with an `op::eq` through it and its `op::hash(x: T) -> u64`; a key holds no Array, Slice or Map. The accessors read the buffer:

```
let p = a.ptr()              // *T, read-only: any Array, [N]T or slice, also an empty one; s.ptr() on a Str or String
f(&mut a[0])                 // *mut T for C to write into: a let mut Array, not empty
let q = &a[i]                // *T to the element where it is; &mut a[i] a *mut T: for own elements too,
                             // and through a *Array[T], a []T, a slice or a [N]T; a[i] copies a plain element
len(a)  a.len()  cap(a)      // a.ptr, a.len, a.cap as fields are private
a.byte_size()                     // len times the element's size, in bytes
a.as_bytes()                 // *u8 for C that takes any data (GL buffers, textures)
mut a.as_bytes_mut()      // *mut u8 for C to fill, as glReadPixels into an Array[f32]
let v = #unsafe Array[int].from_ptr(&xs[0], 3)   // C memory as an Array: len = cap = 3, nothing copied
```

`from_ptr` is declared `pub #unsafe #builtin fn from_ptr[T](p: *T, n: int) -> Array[T]`, and a call is
checked against that signature, so `p` takes a `*T` (write `&x`, not `&mut x`; a `*mut T` value is fine).
Two notations exist only in these declarations: `values: ...` for the arguments of `println` and its kin, and
`#any` for a type that no single type describes (decided by the compiler builtin).

The builtins and `std/` follow one convention: a read-only parameter is never a `*Array[T]`. A function that reads
elements takes `[]T`, one that writes elements takes `[]mut T`, only `push pop clear resize insert_at remove_at` and
the like take `*mut Array[T]`, and `cap` stays on `*Array[T]`. A `String` is passed by value where it is only read.
`*Map[K, V]` stays, and so does `*Array[T]` in a generic function that must also work for own elements: a by-value
`Array[own File]` or `Map[Str, own File]` would be consumed by the call, and a slice of own elements does not exist.
Use `&a[i]` or `&mut a[i]` for a pointer to an element.

## Slices

`Slice[T]` is a view of n elements that something else owns: `{ ptr, len }`, no capacity, no allocation. It is declared in
`std/array.pmr` and written `Slice[T]` and `Slice[T, mut]`, or `[]T` and `[]mut T`: two spellings of one type
(`*[N]T` is a pointer to a fixed array, `*[]T` a pointer to a slice).

```
let mut a = [5]int[1, 2, 3, 4, 5]
let s = a.slice(1, 3)               // Slice[int] [2, 3], shares a's buffer, bounds-checked
println(sum(s))               // fn sum(xs: []int) -> int
let mut w = mut a.slice(1, 3)    // Slice[int, mut]: a writable view
set w[0] = 7                        // a is now [1, 7, 3, 4, 5]
s.len  s.ptr  len(s)  s[i]  for x in s  for i, x in s  for p in &s  for mut p in &mut w
clone(mut allocator, s)                             // an Array of its own; mut w.sort(); as_str(bytes); w.byte_size()
s.push(9)                           // error: Slice has no push
println(sum([1, 2, 3]))             // a list is a []T as it is: no &, no [3]int before it
let path: []Str = [root, "bin", name]               // runtime values: a [3]Str in this frame, viewed in place
let picked: []Str = if deep then [root, "a"] else [root]   // arms of different lengths meet as the []T
```

- **Mutability is in the type.** `a.slice(i, j)` is a `Slice[T]`, its `ptr` a `*T`, and no binding makes its elements
  writable (`its elements are read-only`); `mut a.slice(i, j)` or `mut p.slice(i, j)` is a `Slice[T, mut]`, its `ptr` a
  `*mut T`, written through a `let mut`, a `mut` parameter or a `*mut`. `[]T` is `Slice[T]`, `[]mut T` is
  `Slice[T, mut]`, and a `Slice[T, mut]` passes and converts to a `Slice[T]` wherever one is wanted.
- **`ptr` and `len` are public fields**: read and `set` them like a struct's. Writing `len` can break the bounds checks
  of that slice, which is the only thing it can break. No `#unsafe`.
- **Conversions** at a slice parameter, `[]T` or `Slice[T]`: an `Array[T]`, a `[N]T`, a list or a slice, or a pointer
  variable to one, each as it is: `sum(&a)` is an error; `&mut a` and `mut p` are for `[]mut T`. Also a `Str` or a `String`
  when `T` is `u8`. A read-only view of `Array[*mut Row]` can be passed as `[]*Row`.
  A generic `[]T` parameter infers `T = *Row`, so a predicate can read each row.
  Methods such as `e.ptr()`, `e.byte_size()`, `e.as_bytes()` and `e.contains(x)` work on a `[N]T` as on an `Array`.
  At `[]mut T`: a writable source with the mark `&mut a` or `mut p`, a writable `String`, never a `Str`; a writable
  slice is handed on as `mut w`. The callee gets the view by value, so writing `len` there leaves the source alone;
  element writes reach the shared buffer. A bare `[]` supplies an empty `[]mut T` when the element type is known.
  Outside a call, an `Array[T]` and a `[N]T` convert to `Slice[T]` where one is expected (`let s: []int = a`, a struct
  field, a `set`, a `return`, the arms of an `if` or `match`), and so does a list `[a, b, c]`.
- **A slice is a pointer.** One cut from a local `[N]T`, or made of a list of runtime values (`[root, "bin"]` is a
  `[2]Str` in the frame), cannot be returned, stored longer than the function or held by a global `[]T`; a list of constants is data that lasts. A slice of
  arena memory must remain alive until the last use; debug builds check recorded pointers when the memory is freed. `Slice[T]` prints like `Array`: `[1, 2]`.
- Slices of own elements do not exist. `Str.slice` and `String.slice` still give a `Str`; `clone` gives an `Array`.
- `#unsafe xs.unchecked()` gives an `UncheckedSlice` (`#unsafe mut xs.unchecked()` for writes); debug checks bounds, `--release` omits them, so keep indexes in range.

## Loops and blocks

```
for i in 0..n { }            // excludes n
for i in 0..=n { }           // includes n
for x in arr { }             // copies; for i, x in arr gives the index too; also over a [N]T and a Slice
for mut p in &mut arr { }    // p: *mut T into arr; arr is let mut; `for mut p in mut a` when a is a *mut Array
for p in &arr { }            // p: *T, read-only pointers
for mut row in rows { }      // rows: Array[*mut Row]. row: *mut Row, the loop's copy of the pointer: set row.hp = 1, heal(mut row)
for k, v in map { }          // for k, mut v in &mut map gives v: *mut V
for v in map.values() { }    // an iterator (std/iterator), like xs.iter() and m.keys(): xs.iter().skip(1).find({ x => x > 2 }), m.values().into_array(mut allocator)
for i, x in xs.iter().skip(1).each_indexed() { }   // an iterator yields one value; each_indexed adds its place in the chain, from 0
for i, s in table { }        // a user type: its op::each (op::each_mut for `mut`: for i, mut s in &mut table), see Index overloading
for b in s.as_bytes() { }    // a Str is UTF-8, so bytes are asked for by name, s.byte_at(i) for one; for c in s.chars() gives code points
// only `for mut p in &mut a` writes into a; `for p in &mut a` and `for mut p in &a` are errors
outer: for ... { break outer }
loop { } while c { }

fn each_even(n: int, body: #block(i: int)) {   // a #block function is expanded inline
    for i in 0..n {
        if (i % 2) == 0 {
            body(i)
        }
    }
}
for i in each_even(10) { println(i) }
mut xs.sort_by({ a, b => a > b })               // a block argument to a builtin
find_first(&xs, { x => x > 8 })                // or to your own #block function
row(gap = 2, { draw() })                        // the #block is the one last parameter; a block may follow named arguments
twice({ set n += 1 })                          // no parameters, no =>
```

`for mut x in a` with no mark on `a` copies each element, to write through the `*mut` the copy holds: over an Array, a
`[N]T`, a writable slice, a Map's values or a Channel's messages. `a` is only read, and the copy stays as it is, like a
`*mut` parameter: `set row.hp = 1` and `heal(mut row)` write the row, `set row = other` is an error, since that write
would be lost. An element type with no `*mut` in it is the error `for mut needs &mut a`. To store another pointer in
the array, take the cell: `for mut slot in &mut rows { set *slot = other }`.

The body of a `for` cannot change the container it iterates (`push`, `remove`, a `set` of it, `set m[k] = v`): collect
the changes and make them after the loop. Its elements stay writable.

Ranges count upward. Descending literal bounds are an error; dynamic bounds with start greater than
end produce no iterations. For counting down, use `let mut i = 3; while i > 0 { set i -= 1 }`.
Both bounds are evaluated once. Inclusive ranges safely include the largest integer of their type.
An index loop says the index is needed: `for i in 0..xs.len()` whose body uses `i` only as `xs[i]` (and
never xs whole, nor all of what holds it) is a warning that names the element loop, `for mut x in &mut xs`.
Any other use of `i`, as `ys[i]` or `i + 1`, keeps it quiet.
A loop whose only statement pushes an element into an Array can use `into_array` or `map_into_array` to build it,
or `extend` or `extend_as` to append. To keep every piece of `s.split(",")`, use `s.split_collect(mut allocator, ",")`.
A long `#block` function whose body ends up pasted many times (through other `#block` functions too) is a
warning at its declaration: keep in it only what calls the block, the rest in ordinary functions.

`return` inside a block returns from the function the block is written in.

## Function pointers

`*fn(params) -> R` is a C function pointer to a plain function (a generic needs a concrete `*fn` annotation to select its instance; inline, extern and `#unsafe` functions have no address). The
function's name is the value; the parameter names in the type are optional, and a call takes positional arguments.

```
fn double(x: int) -> int { return x * 2 }
fn apply(f: *fn(int) -> int, x: int) -> int { return f(x) }
struct Op { name: Str, run: *fn(x: int) -> int }
let OPS: Array[Op] = [Op(name = "double", run = double)]

let f: *fn(int) -> int = double
println(f(21), " ", apply(double, 4))
for op in OPS { println(op.name, " ", op.run(5)) }   // a field of *fn type is called like a function
let fs: Array[*fn(int) -> int] = [double]
(fs[0])(1)                                               // fs[0](1) would be a call with type arguments
```

No closures: nothing is captured, so `#block` stays the way to hand code its surroundings. A `*fn`
does not cross to C. `thread::spawn` and `web::run` take one: a name or any `*fn` value.

## Modules

One file is one module, or one folder: when `lib/md/md.pmr` exists, every file in `lib/md/` is module `md`, with shared private names and no imports between its files (a library split by topic; spec modules 1c). `import "lib/geom"` (relative to the project folder,
the main file's folder), `import "../game/world"` (relative to the importing file, for a tool in
`tools/` that uses the game's modules) or `import "std/os"`. A project needs no build file:
`pomar build dir` takes the folder's `main.pmr`, or else its one file that
declares `fn main`, and names the output after the folder. `pomar check dir` checks the
whole folder in one pass: every file with `fn main`, the modules nothing imports and the
`_test` files. Libraries a module
needs are declared in it with `#library`.

Code for one OS goes in its own file, as in Go: module `sys` is `sys.pmr` plus `sys_linux.pmr`, `sys_android.pmr`, `sys_macos.pmr`,
`sys_windows.pmr`, `sys_wasm.pmr` (`--target wasm`/`web`) or `sys_unix.pmr` (linux, android and macos), whichever exist for the
build's `--target` (else the host). Android is a Linux, as in Go: it takes the `_linux` files too, but an `_android` file replaces
its `_linux` sibling. The files share private names and imports, so `sys.pmr` calls a private `fn family()` that each OS file declares.
`import "lib/sys_windows"` is an error; `pomar check file.pmr --os windows` checks another OS's files. Use names as `geom::length(v)`; declarations are
private unless `pub`. `v.length()` finds `length` in the current module or in
the module that declares the type of `v`. An import takes its last path segment as a name, like a declaration;
`import "scenes/scene" as sc` names it `sc` instead (`sc::new()`, `sc::Scene`, `use sc`), so the file may declare
its own `fn scene`. An import nothing names is a warning, and `as _` is an error: `pomar check dir` already checks
the modules nothing imports. `mem::` needs no import. A function of this module named like the prelude's (`get`, `split`, `sum`) does not hide it:
a bare call picks by the first argument's type, so `get(&bag, 0)` is yours and `get(&m, "k")` on a Map the
prelude's. When both take that type, the call is an error: rename yours, or write `str::split` for the prelude's.

## Build constants

`import "std/build"` gives the build as constants: `build::DEBUG`, `RELEASE`, `TEST`, `LINUX`, `ANDROID`, `MACOS`, `WINDOWS`,
`WASM`, `UNIX`, `CPU_X64`, `CPU_ARM64`, and `OS` and `ARCH` as `Str` for printing. `LINUX` is true on Android too. An `if` on them keeps one arm:
the other is still checked, but no code is made for it and the functions only it calls are not compiled.

```
if build::DEBUG { println("frame ", n, " took ", ms, "ms") }   // nothing in --release
println(build::OS, " ", build::ARCH)                     // linux x64
let VERBOSE = build::DEBUG and build::flag("verbose")   // your own constant: an if on it folds too
let BUF = if build::WASM then 1024 else 65536            // sizes a [BUF]u8
fn trace(body: #block()) {                                  // trace({ dump(x) }) is free in --release, dump too
    if build::DEBUG {
        body()
    }
}
if build::flag("profile") { set frames += 1 }               // pomar build . --flag profile
```

Conditions fold through `not`, `and`, `or` and global `let`s. A flag is on or off and its name is a string
literal; a `--flag` no `build::flag` asks for is a warning. Code that only compiles on one OS still goes in that
OS's file (see Modules): both arms of the `if` must compile everywhere. A block handed to an inline function
whose only call of it sits in a dead arm is dead too, so the functions only that block calls are not compiled.

`std/log` (`import "std/log"`) prints the local time, a level, the caller's file and line, and the message to
stderr, the level in color when stderr is a terminal (not with `NO_COLOR` set or `TERM=dumb`):

```
log::debug("frame ${n} took ${ms}ms")   // debug builds only: the message is #text, so --release drops it and what only it calls
log::info("listening")                             // 14:03:07.124 INFO  main.pmr:8 listening
log::warn("retry ${i} of ${max}")           // WARN, in yellow
log::error("${path} is gone")                // ERROR, in red
log::set_level(log::Level.Warn)                    // Debug Info Warn Error Off; LOG_LEVEL=warn does the same, this wins
log::set_time(false)                               // no time: output that must not change between runs
let _ = log::to_file("app.log")                    // best effort: append there if opening the file succeeds
```

Lines from threads that log at once never mix, on stderr or in the file (up to 4KB a line); the file opens per line so a crash loses nothing.

## Testing

`pomar test dir|file.pmr ...` is `go test`: a `<module>_test.pmr` file next to `<module>.pmr` holds top-level
`fn test_<name>()` functions and shares the module's private names and imports. A folder tests every module under it
that has a `_test` file (the main module too, its `fn main` not run), skipping folders named `testdata` or starting with
`.` or `_` as Go does; a file, `foo.pmr` or `foo_test.pmr`, tests its module; no path is `.`. What differs from Go:

```
fn test_blank() {                     // in words_test.pmr, for module words
    assert(blank(""), "empty")        // blank is private to words
}
```

- A test takes nothing. It fails by a panic or a failed `assert`, or by an error when its result is `Nothing | E`.
  Another signature is a compile error; a `test_` fn outside a `_test` file is an ordinary function.
- Each test runs in a process of its own, so a panic fails that test and the rest still run. `--timeout 30s` kills a
  longer one, which fails with what it printed (default 10s; `ms`, `s` or `m`, 0 for no limit).
- The modules a tested module imports read their `_test` files too, so a `pub` helper in `editor_test.pmr` serves the
  tests of every module that imports `editor`. Only the named modules' tests run; std and vendor never read theirs.
- `foo_unix_test.pmr` and `foo_linux_test.pmr` (OS before `_test`) are read only on those OSes. Normal builds never
  read `_test` files, and `import "foo_test"` is an error.
- A `_test.pmr` with no module beside it (`tests/rename_test.pmr`) is a test-only module (like Go's `package foo_test`):
  nothing can import it, so it may import any module of the program and gets their `pub` test helpers.
- Several paths are each built and run on their own (one binary per path, one summary at the end; build failures count as `did not build`).
- Flags: `--run substr` (names are `module.test_x`, shown without module unless two share it), `--failed` (only what failed
  last time on this path), `--slowest N` (the N slowest after the summary), `-v`, `--list`, and build flags (`--release`;
  `--target wasm` runs each test under node, other `--target`s under qemu or wine like `pomar run`).

Each test prints `run test_x`, then `ok` or `FAIL test_x (0.00s)` with its output, then `N passed, M failed` (exit 1 on any failure).

## Standard library and vendor

The prelude (`std/core`, `std/str`, `std/array`, `std/map`, `std/string`) is in every program; the rest is imported
by path. `pomar api std/x` prints a module's surface, `pomar api std/x name` one name's whole doc. doc/std.md
walks each module with its idioms, the part the signatures cannot show.

| Module | What it is |
|---|---|
| `std/mem`, `std/op` | the Allocator, arenas and allocation; the operator, equality, ordering and `for` hooks. Both need no import: `mem::`, `op::` |
| `std/heap` | a bounded TLSF heap for data freed one by one; pair it with arenas (see Memory) |
| `std/iterator` | `Iter[S, T]` over a cursor, with Rust-style adapters and terminals; `xs.iter()`, `m.values()` give one |
| `std/collections` | `Set`, `Deque`, `BinaryHeap`, `BitSet[E]` of enum flags; `BTreeMap` (sorted), `SecureMap` (untrusted keys), `SlotMap` (stable keys) |
| `std/prop` | property tests: `prop::check` runs a body on generated input, shrinks a failure and prints a `prop::replay` tape |
| `std/utf8`, `std/unicode` | the encoding, strict as Go's; categories, simple case mapping, grapheme clusters |
| `std/regex` | RE2 syntax plus lookahead and back-references, leftmost-first, byte offsets; a backtracker: past `regex::MAX_STEPS` it counts as no match |
| `std/json` | strict RFC 8259: a `Value` tree, a `Writer` that nests with blocks, a `Reader` that pulls values, `encode`/`decode` through `json::to_json`/`json::from_json` |
| `std/toml` | TOML 1.0, `Doc.parse`, dotted paths and a line-by-line `Writer` |
| `std/base64`, `std/enc` | standard and URL-safe Base64 with or without padding, and hex |
| `std/crypto`, `std/hash` | SHA-256, HMAC-SHA256 and ChaCha20 in `crypto`. CRC-32C, FNV-1a, wyhash and SipHash in `hash` |
| `std/gzip` | gzip, zlib and raw DEFLATE streams, CRC32 and Adler32, after Go's; pure pomar |
| `std/bin` | numbers in bytes, le and be, varints; no allocation |
| `std/time` | the monotonic clock as `Instant` and `Duration`, the wall clock, `Date` arithmetic |
| `std/flag` | command-line flags after Go's `flag`: typed handles, `-x`/`--x`, aliases, Go's usage text |
| `std/rand`, `std/math` | seeded xoshiro with no global state; constants and functions |
| `std/math32` | `math`'s constants and helpers in `f32` |
| `std/vecmath` | `Vec2 Vec3 Vec4 Mat4 Quat` in f32 with operators; column-major matrices as OpenGL lays them out |
| `std/os`, `std/path`, `std/slashpath` | args, files, folders, env, exit, also under wasm; `path` on this OS's paths (Go's `filepath`), `slashpath` on '/' text such as URLs (Go's `path`) |
| `std/process` | run programs with no shell; pipes are `os::File` values; native only |
| `std/net`, `std/tls`, `std/http` | TCP after Go's `net.Conn`; TLS 1.2 with BearSSL, always verifying; HTTP/1.1 client and server |
| `std/fetch` | HTTP requests that do not block, for a frame loop: the browser's `fetch` under `--target web`, std/http elsewhere |
| `std/log` | leveled messages on stderr, in colour on a terminal, `LOG_LEVEL` |
| `std/tui` | immediate-mode terminal UIs: widgets draw and return what happened; `examples/tui/` |
| `std/tui/extras` | a month calendar, big letters and Markdown, on std/tui's public API |
| `std/thread`, `std/web`, `std/build` | see Threads and channels, The browser, Build constants |
| `vendor/sdl3`, `vendor/raylib`, `vendor/gl`, `vendor/stb` | C bindings: the C name without its prefix in snake_case (`gl::draw_arrays`), a few safe helpers on top; `vendor/gl` runs on WebGL2 under wasm. One example each in `examples/vendor/` |

## The browser

`--target web` compiles as `--target wasm` and writes a folder: `name.wasm`, `pomar.js` (the runtime), `libs.js`, and
`index.html`, a full-window canvas. Serve the folder over http (a `file://` page cannot fetch the wasm). `println` goes
to the console a line at a time, a panic or nonzero exit also shows its message on the page, and `os::args()` is the URL's
query split at `&` (`?level=2&fast` is `["level=2", "fast"]`). `std/os` files are an in-memory map: `--preload p` (a file
or folder, repeatable, inside the current folder) is copied into the output and fetched before `main`, so
`os::read_file(mut allocator, "data/map.txt")` stays synchronous and `write_file` writes into the map.

A browser must not block, so a program that animates hands its frame function to `std/web`:

```
import "std/web"
struct Game { x: f64 }
fn frame(g: *mut Game, allocator: *mut mem::Allocator, dt: f64) -> bool {  // dt: seconds since the last frame, 0 the first time
    loop {
        let e = web::Event.poll() orelse break
        if e as web::Event.Key { if e.code == web::KEY_ESCAPE then return false }   // false: stop
    }
    set g.x += dt * 10.0
    return true
}
#alloc fn main() {
    let mut frame_arena = #alloc mem::Arena.create(4 * mem::MB)
    let mut g = Game(x = 0.0)
    #alloc web::run(&mut g, &mut frame_arena, frame)                // nothing after it: in a browser it never returns
}
```

- `#alloc web::run(&mut state, &mut frame_arena, frame)` takes the state, frame arena and a `*#alloc fn(*mut S, *mut mem::Allocator, f64) -> bool`
  (a plain function fits too), passing the state to every frame. In a browser it returns to the page, which calls `frame` on
  each `requestAnimationFrame` until it returns false. Natively and under `--target wasm` it loops back to back and returns.
- `web::run` passes the frame arena's Allocator to the callback and frees the arena after each frame. The frame may be `#alloc`: in a browser all work after `main` runs in it, GPU uploads included. Allocate lasting state in a separate arena or heap. The browser keeps `main`'s frame, so a local of `main` is a valid state.
- `web::Event.poll() -> ?web::Event`, an enum: `Key { code, down, mods }` (the browser's keyCode, `web::KEY_LEFT` and friends;
  `mods` is `collections::BitSet[web::Mod]`, so `mods.has(web::Mod.Ctrl)`), `MouseMove { x, y }`, `MouseButton { button, down, x, y }`,
  `Wheel { dx, dy }`, `Touch { id, phase, x, y }`, `Resize { w, h }`, `Focus: bool`, `Text: u32` (typed code point after `Key` down;
  none for Ctrl or Meta shortcuts), `Paste: web::Pasted` (`bytes`; `pasted.text(mut allocator) -> ?Str` reads it once). Positions
  are canvas pixels; the page writes them into a 256-slot ring in wasm memory without calling in per event (none natively/node).
- The page: `web::set_cursor(web::Cursor.Text)` (CSS cursors), `web::set_title(s)`, `web::clipboard_write(s)` (call in the frame
  after the key or click: browsers allow it only then), `web::prefers_dark() -> bool`. Clipboard reads come as `Event.Paste`. Natively they do nothing.
- `web::Size.canvas() -> web::Size` (`w`, `h` in device pixels; 0 natively), `web::scale() -> f64` (`devicePixelRatio`; 1 natively),
  `web::now() -> f64`, `web::Frame() -> web::Frame` (`ms`, `bytes`, `allocs` of the last frame).
- A server: `std/fetch` is the page's `fetch`, polled instead of awaited. `fetch::Request.get(url)` (also `post`, `send`) starts
  it and returns an own handle; `r.done()` on a later frame, then `fetch::finish(own r, mut allocator)` gives `http::Response | http::HttpError`
  in that allocator, or `fetch::abort(own r)` drops it. Relative URLs resolve against the page; natively full URLs go through std/http (doc/std.md, std/fetch).
- JS libraries: `rt/wasm/libs.js` exports a list of `(h) => ({ ...env imports })`, merged into `extern` imports (FFI §6) and
  copied next to `pomar.js` with its imports. A module adds its own with `#js_source("file.mjs")` (§6a).

## FFI

```
#link("abs") extern fn c_abs(x: i32) -> i32
let y = #unsafe c_abs(-3)
#unsafe fn raw(p: *u8) -> int { return int(*p) }   // callers vouch for it: #unsafe raw(p)

#library("SDL3")                         // links SDL3 for every program that imports this module
#library("SDL3", windows = "SDL3.lib")   // a different name on one OS: linux, android, macos, windows
#library("dl", only = linux)             // only on one OS; linux covers android, which takes the linux name unless it has its own
#framework("Cocoa", only = macos)        // a macOS framework
```

Own C files are compiled for you, cached, and linked:

```
#c_source("c/stb_impl.c")                                      // relative to this .pmr
#c_source("c/enet/*.c", include = "c/enet/include", define = "X=1", only = linux)
#js_source("page.mjs")                                         // JS for this module's externs under --target web and wasm
```

A `#js_source` library goes into the page beside the runtime's, its `./` imports with it
(`examples/web_hello/`; FFI chapter, section 6a).

The values are library names, never flags; the compiler spells them for the
linker in use (`-lSDL3` for cc, `SDL3.lib` for MSVC). The OS is the `--target`'s,
else this machine's. Under `--target wasm`
they are skipped: the host provides the calls.

Numbers, `bool`, pointers and plain structs cross. A struct goes by value, as an argument or a result,
in C's layout and calling convention, when every field crosses too (nested structs, `[N]T` fields):

```
struct Vec2 { x: f32, y: f32 }
#link("b2Body_GetPosition") extern fn body_get_position(b: BodyId) -> Vec2
```

Own structs, `#packed` ones and anything holding a `Str`, `Array` or enum are rejected, and
the error names the field. Under `--target wasm` a struct by value needs `#c_source` C in the same
module and no pointer fields. Pass a `Str` as `s.ptr(), s.len()` and an `Array` as `a.ptr(), len(a)` (`&mut a[0]` for a buffer C fills), or as `a.as_bytes(), a.byte_size()` to a C `void *`. C memory comes back as
`#unsafe Str.from_ptr(p, n)`, `#unsafe Str.from_cstr(p, maxlen)` or `#unsafe Array[T].from_ptr(p, n)`.

## Panics and the call chain

A panic prints its message at `file:line`, then a stack trace, innermost first, and exits with 101:

```
game/world.pmr:40: panic: Array full
  at game/world.pmr:40 in spawn
  at main.pmr:9 in main
```

- Every runtime panic does this: `panic`, `assert`, bounds checks, overflow, division by zero, conversion checks, the
  debug stale-pointer check, a full `Array` or `Map`, `orelse panic`. A thread's panic prints that thread's chain.
  Past 30 frames it shows the first 20, `... N more`, and the last 10.
- Debug builds have it at no run-time cost: the chain is rebuilt when the panic happens. `--no-stack-trace` turns it
  off. `--release` has none unless `--stack-trace`, and there the C compiler's inlining can drop a small function's
  frame. Under `--target wasm` it costs a few instructions per call (about a third on a recursive `fib`).
- A frame's line is the statement that holds the call: a call in its second line reports the first. A panic in the
  runtime itself (`arena region exhausted`) shows the statement that called it.
- Inline functions (those with `#block` parameters) have no frame: a panic in one is reported in its caller. Code
  inlined from another module shows its own location marked `(inlined)`, then the calling frame.
- Runaway recursion ends in `stack overflow in f` and the chain, not a segfault. The stack is 256 MB natively and
  65535 frames under wasm, where a function with big locals can still hit node's `RangeError: Maximum call stack size
  exceeded`. `--release` without `--stack-trace` keeps the OS's stack, and overflow there is a plain segfault.
- macOS shows names and files without lines, and its stack overflow is a plain segfault. Under wine 10 an overflow
  ends with exit code 1 and no chain. A stripped executable or one without `/proc` prints no chain.

How it is built: [architecture](architecture.md), The call chain of a panic.

## Formatting

`pomar fmt` has one style and no options, like `gofmt`. `pomar fmt dir|file.pmr ...` rewrites the files in place
(the default is `.`; folders named `testdata` or starting with `.` or `_` are skipped) and prints the ones it changed; `--check` only prints
them and exits 1 when there are any; `--stdin` formats standard input to standard output. A file that does not
parse is left alone; found in a folder it is skipped without its errors. Before a file is written the result is parsed again and must hold the same tokens and
comments (but for the one rewrite below), so a formatting bug can only refuse a file, never change a program.

- 4 spaces, no tabs. At most one blank line in a row, none after `{` or before `}`. Spacing is rustfmt's: `a + b`,
  `x: T`, `-> R`, `{ x => y }`, `f(a, b)`, `xs[i]`, `0..n`, `&mut x`, `-x`, `not x`.
- Lines are 120 columns, but the formatter never breaks a list for width: you choose. A list (arguments, parameters,
  fields, array elements) written on one line stays on it, however long. Written with a line break after its
  opening bracket, after a comma or before its closing bracket, it goes one item a line with a comma after
  every item. A line break inside an item does not count, so `mut xs.push(mut allocator, Ship(` with its fields
  below stays so. A chain of operators keeps its shape the same way: written on one line it stays there, and
  written with a line break at any of its operators it breaks after each one.
- A chain written one `.call()` a line keeps its lines.
- A block holding one statement, written on one line, stays on one line when it fits; any other block is a
  statement a line, and `;` go. An `if` block stays on the condition's line only when it leaves (`if c { return }`,
  `{ break }`, `{ continue }`) or is empty; `if hot { set c = lit }` becomes three lines. In an `if` with an `else` every block is expanded, and `else` follows the `}`.
- Match arms (`if x == { … }`, `if e as E.{ … }`) go one arm a line, even when they would fit on one.
- A `then`-form `if` that does not fit on one line becomes blocks, and so does the rest of its `else if` chain:
  there is no `then` or `else` at the start of a line.
- Arrays written as rows keep their rows and the blank lines between items, and columns of numbers line up to the right.
- Lined up in runs of lines: trailing comments (3 spaces after the longest code), field and payload types, `=` of
  named arguments and globals, `extern fn` after `#link(...)`, the `=>` of match arms on consecutive lines;
  parameter types (with a default apart from without), then defaults' `=`; a `let` or `set` whose value is a one-line
  `if … then … else` its comparison, `then` and `else`; one-line fns with the same words before `fn` their name, `(`, `->`, `{`;
  one-line structs, enums and errors with the same words before the keyword their `{`;
  three or more one-line calls (statements or array items) to the same callee, same argument count and names, their arguments;
  the `orelse` of one-line statements that open no block. A line over 16 columns wider than the rest of its run is not padded,
  nor one that padding would push past 120 columns.
- `//` is followed by a space.

## Doc comments and pomar api

A doc comment is the `//` lines right above a declaration. Write it short and easy to parse: one line is
best, but never drop a fact to save words.

```
// Adds x at the end, growing the Array through allocator when full.
// panics: the allocator cannot grow the buffer
// cost: amortized O(1); doubles capacity in allocator when full
pub #builtin fn push[T](a: *mut Array[T], allocator: *mut mem::Allocator, x: T)

// The pieces of s between the non-overlapping occurrences of sep, as slices of s.
// A sep that is not in s gives one piece, s; the empty s gives one empty piece.
// panics: sep is empty
// cost: one Array in allocator; the pieces share s's bytes
pub fn split_collect(s: Str, allocator: *mut mem::Allocator, sep: Str) -> Array[Str] {
```

- The first line is one sentence: what the thing is or does. `pomar api` shows only it.
- Then any lines of prose: edge cases, what the result shares, how to call it.
- Then `panics:` and `cost:`, one line each, last. `panics:` says when, `cost:` says how much and
  whether it allocates, and where (the named allocator, a heap, the C heap). Leave out `panics:` only when it
  never panics, so `grep -n "panics:" std/*.pmr` lists every way std can stop a program.
- A comment above a run of one-line declarations with no blank line between serves the whole run (constants, overloads, `sin cos tan`).
- A file's module doc is the comment block at its top, followed by a blank line.
- No history, no restating the signature, no "This function...".

`pomar api` prints a module's surface: each pub declaration, its signature on one line (a struct with its pub
fields, an enum with its variants), and the first sentence of its doc, with the `panics:` line beside it.

```
pomar api std/os                 # one module; std/ and vendor/ resolve like an import
pomar api std/os read_file       # one name: the signature and the whole doc
pomar api std/os File            # a type, then its functions: constructors, first parameter, hooks, also takes, returns
pomar api std/os File.open       # a function declared on a type
pomar api std File               # find the type under a folder, with its functions from every module there
pomar api std --takes net::Conn   # only the functions that take it; a bare name matches any module's
pomar api .                      # every module under a folder
pomar api vendor/gl | grep -i texture
pomar api std/os --all           # private declarations too
```

For a type, "first parameter" lists the functions a dot-call reaches (`file.read(buf)`); `String` also lists `Str` functions and `Array` those on `Slice` (dot-call converts to them). A `#builtin` constructor shows as it is called (`Array[T].with_cap(allocator: *mut mem::Allocator, cap: int) -> Array[T]`), since `with_cap[int](8)` is not a form. Overloads with the same doc line print once with joined types: `json::to_json(x: f64 | f32, w: *mut Writer)`. A pub name with no doc shows `(no doc)`; an `extern` with none shows the C function it binds, `(C: glViewport)`. A function whose body calls `panic` or `assert` with no `panics:` line shows `panics: undocumented` (`-> Never` is exempt). The full suite fails when std or vendor shows either; user code is never asked. `--os` picks another OS's files, as for `pomar check`.

This guide is what an agent keeps in its context, so it has a limit the suite checks: under 1000 lines. Module
detail goes to doc/std.md, the reasons to doc/spec/, and what a signature and its doc comment can say goes there.
What works as in Go, Rust, C or Zig is named so, with only the differences.

## Limits

These counts are capped. Going past one is the error `more than N ... is not supported`.

| What | At most |
|---|---|
| Parameters of a function | 64 |
| Arguments of a builtin like `println` or `fmt` | 32 |
| Parameters of a `#block`; type parameters, type arguments | 16 |
| Variables of a `for` | 8 |
| Cases in one `if x == { ... }`, excluding `else` | 4096 |
