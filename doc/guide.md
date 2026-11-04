# Writing pomarlang

A practical cheat sheet for the language as the compiler implements it. The
chapters in `doc/spec/` give the reasons; this page gives the forms.

```
make                                  # builds build/pomar and build/rt.o
./build/pomar build .                 # a project: the folder's one file with fn main; output named after the folder
./build/pomar run . -- args           # build and run a project
./build/pomar run file.pmr -- args    # build and run one file
./build/pomar build file.pmr -o out   # build an executable
./build/pomar check file.pmr          # only check
./build/pomar check . --watch         # check again on every save
./build/pomar test .                  # run the tests: every module with a _test file (see Testing)
./build/pomar test file.pmr --run name -v   # one module's tests, those whose name has "name", with output
                                      # on a terminal, phase timings go to stderr; --time forces them, --quiet hides them
./build/pomar build file.pmr --release      # optimised: tinygen's C through the C compiler at -O2
./build/pomar build file.pmr --release --unchecked   # and + - * wrap, u8(x) truncates: no overflow or conversion checks
./build/pomar build file.pmr --stack-trace  # panics print the call chain (on in debug already; see Panics and the call chain)
./build/pomar build file.pmr --no-stack-trace   # debug without the chain
./build/pomar build file.pmr --cc           # debug, but objects from the C compiler instead of tinygen
./build/pomar build file.pmr --cc=clang     # pick the C compiler (default: $CC, else cc)
./build/pomar build file.pmr --emit-c       # also keep the generated C file
./build/pomar build file.pmr --flag profile # build::flag("profile") is true, see Build constants
make wasm                             # also builds the wasm32 runtime
./build/pomar run file.pmr --target wasm   # wasm32, run under node
./build/pomar build file.pmr --target wasm -o prog.wasm
./build/pomar build file.pmr --target web -o out/   # a page: out/index.html, out/pomar.js, out/file.wasm
./build/pomar build file.pmr --target web --preload data/   # also fetch data/ for std/os before main
./build/pomar run file.pmr --target web    # builds file-web/ and says how to serve it
./build/pomar build file.pmr --target macos-arm64   # another machine: zig cc compiles the runtime and links
./build/pomar run file.pmr --target linux-arm64     # runs under qemu-aarch64 (windows-x64 under wine)
./build/pomar fmt .                   # format in place, see Formatting
./build/pomar api std/os              # a module's pub surface, see Doc comments and pomar api
```

`--target` takes linux-x64, linux-arm64, macos-x64, macos-arm64 and windows-x64 too.
tinygen writes the objects for that machine, and `zig cc` (on PATH) compiles the
runtime and the `#c_source` files and links, so no SDK is needed for programs that
only use libc. The runtime is compiled once per target and cached in `~/.cache/pomar`.
`#library` names and `only =` follow the target. A library other than libc has to
exist for the target, and `--cc=name` replaces zig with your own cross compiler.
The target that is this machine builds as if `--target` were not given.
Windows programs use MinGW's C library (zig's UCRT), take their arguments and paths as UTF-8,
and write `\n` as is. A glibc arm64 program needs an aarch64 sysroot under qemu
(`QEMU_LD_PREFIX`).

## Names and lines

- `CamelCase` is a type or a variant. `snake_case` is a value, function, field
  or module. A name with no lowercase letter and at least two capital letters is a value, for constants (`MAX`, `KEY_F1`, `GL_TRIANGLES`). Digits and underscores do not count as letters, so `T`, `F1`, `V2`, `A4` are type names (type parameters, variants).
- Numeric types are lowercase: `int` (64-bit), `uint`, `i8 i16 i32 i64`,
  `u8 u16 u32 u64`, `f32 f64`, `bool`. Other builtin types: `Str`, `String`,
  `Array(T)`, `Slice(T)`, `Map(K, V)`, `Maybe(T)` (written `?T` for short), `Result(T, E)`
  (written `T or E` for short), `*fn(T) -> R` (the address of a function), `Nothing`, `Never`.
- A newline ends a statement. Inside `( )` and `[ ]` newlines are spaces, and a line that
  starts with `.name` continues the one above, for a chain written one call a line. `;`
  also separates statements.
- `//` comments only.
- `"hello ${name}, ${n + 1} left"` is a `String` built from its pieces, usable wherever a `Str` is:
  `log::warn("retry ${i}")`, `assert(ok, "got ${n}")`. Only `${` is special; `\${` writes it.
- `"""..."""` is a raw string: verbatim, no escapes, no `${`, may span lines (the
  newline right after the opening quotes is dropped). Shaders are written so.

An unknown name gets the closest one in scope of its kind, `unknown type Playr, did you mean Player?`, also
after a module name (`path::jion`), after a dot (`s.bytes()`, did you mean `as_bytes`) and for the
module name itself; two swapped letters are one edit. The first error of a line is the one to fix: a value
whose type failed reports nothing further, and an error shows the fix on the code as written, `write
add(&mut inv)`. A habit from another language is reported with the form to write and taken as that form, so
the type errors come in the same run: a write without `set`, `x?`, `x as f64`, `&&`, `||`, `!`, and a C-style
`if (c) return` or `else return`, a variant written `Bad(line: int)` and a block written `{ a, b -> ... }`. `match`,
`switch`, `while let`, `impl`, tuples, `Point{x: 1}`, a block after the call's parentheses and `s.to_int()` are named with
what to write instead.

## Operators

- The known tiers have precedence, as everywhere: `* / %`, then `+ -`, then `..` / `..=`, then comparisons, then `and`,
  then `or`; left to right within a tier. `a + b * c`, `x % 2 == 0` and `a < b and b < c` read as in C. The bit operators
  `& | ^ << >>` and `orelse` mix with no other operator without parentheses (`a & b | c`, `a + b & 1` are errors), and a
  chain of comparisons `a < b < c` is an error. A side of `and`/`or` with arithmetic in it goes in parentheses as a whole:
  `a == b and (i + 1 < n)`. `not` takes one operand: `not done`, `not (a == b)`, `not a and b`; `not a == b` is an error.
- `and or not` for booleans. `& | ^ << >> ~` for bits. Enums without payloads, `Str`
  and pool handles compare with `==`. `Str` also supports `< <= > >=`, comparing bytes lexicographically.
  Optionals compare with `none` using `==` or `!=` to test presence; their payloads are not compared. On a struct or enum an operator calls the type's function:
  `a + b` is `op_add(a, b)`, `-a` is `op_neg(a)`, `a == b` is `op_eq(a, b)`, `a < b` compares
  `op_cmp(a, b)` with 0 (also `op_sub op_mul op_div op_rem`). The left operand's type decides, and
  a module may declare one `op_add` per type:

  ```
  struct V2 { x: f64, y: f64 }
  fn op_add(a: V2, b: V2) -> V2 { return V2(x = a.x + b.x, y = a.y + b.y) }
  fn op_mul(a: V2, k: f64) -> V2 { return V2(x = a.x * k, y = a.y * k) }
  let c = (a + b) * 2.0
  ```
- Number literals take the type the context asks for: `let x: u8 = 200`.
  `u8 + 100` stays `u8`. Literals joined by operators (`2 * 3`, `10.0 * 0.69`)
  fold into one constant that takes the type of what it meets, and must fit: `2.0 * pow(x, 0.5)`,
  `x + (if c then 1.0 else 0.0)` and `[-1.0, x]` stay `f32` for `x: f32`. Lossless widening is implicit (`u8` to
  `int`, any int to `f64`, `f32` to `f64`); everything else is written out.
- `+ - *` on integers panic on overflow, in `--release` too; only
  `--unchecked` makes them wrap. Hashes and random generators wrap on purpose with
  `wrapping_add(a, b)`, `wrapping_sub`, `wrapping_mul`, in every build.
  Division by zero always panics.
- Lossy conversions:
  `u8(x)` converts and panics when `x` does not fit (truncates with `--unchecked`);
  `#cast(u8, x)` keeps the low bits on purpose, in every build (hashes,
  fixed-point maths); `#bitcast(f32, x)` reinterprets the bits.

## Bindings and mutation

```
let x = 1                 // read-only, deeply: nothing reachable through x can be written
let mut y = 2             // writable
set y = y + 1             // every write is a set
set y += 1                // += -= *= /=
let LIMIT = 10            // at the top of a module, a global; made of literals it is untyped, like them
let AREA = LIMIT * 4      // also a constant: it sizes a fixed array, [AREA]u8
let TABLE = build_table() // may call: computed once at startup, in declaration order, imports first
#unsafe let mut hits = 0  // a global that changes; every write says so: #unsafe set hits += 1
```

A global `let` is read-only like any `let`. One that changes is `#unsafe let mut`, and each write
to it is marked too: `#unsafe set hits += 1`, `push(#unsafe &mut log, x)`, `#unsafe mut log.push(x)`. Reads need no mark. So a
call with no `&mut` or `mut` changes nothing, globals included, and `grep -n "#unsafe set\|#unsafe &mut\|#unsafe mut"` lists
every global write (a bare `#unsafe` also finds the C calls). Prefer state in a struct passed by `*mut`;
the mark is for what has no other home.

Globals are initialised before `main`, imports first, then in declaration order, and an initializer may
call functions: `let TABLE = build_table()`. A function it calls that reads a global declared below reads
it too early; a debug build panics there and names the global, so move that one up.

Parameters are read-only. A `*mut T` parameter lets the function write through
it. A `mut` parameter is the function's own writable copy of a plain value: `fn render(mut b: Band)`,
called `render(b)`. An `own` parameter takes an own value, writable too, and the caller hands it
over with `own`: `close(own f)`. A builder step
that takes `mut d: Div` and returns `Div` chains plainly: `div::div(mut c).column().p(16.0)`.

Pattern bindings are read-only like `let`. Write `mut` to write through them:
`if let mut p = get_ptr(&mut m, k)`, `for mut p in &mut arr`, `{ mut a => ... }`.
`if let mut s = &mut slot { set s.hp = 1 }` (or a `*mut ?T` value) binds a `*mut T` into the optional's payload.

## Calls

```
fn area(w: int, h: int) -> int { return w * h }
area(2, 3)  area(w = 2, h = 3)  area(2, h = 3)   // positional first, then named, on any function
fn greet(name: Str, greeting: Str = "hi") -> String { return fmt(greeting, " ", name) }
greet("bob")  greet("bob", greeting = "hello")   // a parameter with a default is passed by name only
```

## Pointers and call-site marks

```
fn bump(p: *mut Point) { set p.x += 1 }
fn show(p: *Point) -> int { return p.x }

bump(&mut pt)        // &mut takes the address: pt must be let mut
show(pt)             // *T parameters take the address implicitly, no mark
let mut q = &mut pt
bump(mut q)          // passing an existing *mut pointer on needs mut
close(own f)         // handing over an own value needs own
mut arr.push(4)      // dot-call: x.f(a) is f(x, a); mut marks x: &mut arr, or mut p for a *mut pointer p
Pool(Ship).make(8)   // constructor call: fn make in the type's module, result T, ?T or T or E;
                     // pool::Pool(Ship).make(8) binds T = Ship. Camel after the dot is a variant
```

Fields and indexes auto-dereference: `p.x`, `arr[i]` through `*Array(T)` or `*[T]`.

A function that only reads the elements of an array takes `*[T]`, one that writes elements but keeps the length takes
`*mut [T]`, and one that changes the length or capacity (`push`, `pop`, `clear`, `resize`) takes `*mut Array(T)`.
`*[T]` is short for `*Slice(T)`, see Slices below.

## Structs, enums, errors

```
struct Point { x: int, y: int }
let p = Point(x = 1, y = 2)           // every field named, no defaults
pub struct Ship { pub hp: int, name: Str }   // fields are private to their module unless pub:
                                      // other modules read and write hp; name is invisible to them, and
                                      // Ship(...) from another module needs every field pub (use a function)

enum Shape { Empty, Circle: f64, Rect { w: f64, h: f64 } }
let s = Shape.Rect(w = 2.0, h = 3.0)  // the enum name is always written
let c = Shape.Circle(1.5)             // a single payload is positional, read as .value
enum Color { Red, Green, Blue }       // without payloads: int(c) is the tag, 0 for Red; Color(n) the variant
                                      // with tag n, which panics past Blue

if s as Shape.{                        // exhaustive; s is narrowed in each arm
    Empty { println("empty") }
    Circle { println("r = ", s.value) }
    Rect { println(s.w, " x ", s.h) }
}
if s as Shape.Rect { ... } else { ... }
if s as Shape.Rect then return s.w     // then takes one statement, on every if: if c, if let, if x as V
let name = if s as Shape.Circle then "circle" else "rect"   // and every if is a value with then and else
if let v = o then set n += v else e { set n = -1 }   // else follows, with the error bound as ever
if s as Shape.Circle and s.value > 1.0 { ... }      // a guard after and sees the narrowed s; false runs the else
let k = o.kind; if k as Kind.Mesh { k.value }       // only a local narrows: copy a field, an element, a global or *p first
if let v = o and v > 0 then use(v)                   // the same for if let; no guard on an own value
if ch == {                                           // on values: literals, constants, ranges, payload-free variants
    c'+', c'-' { op(ch) }                            // compared with ==, top to bottom; a case written twice is an error
    c'0'..=c'9' { digit(ch) }                        // a..b leaves b out, a..=b takes it
    else { other(ch) }                               // else goes last; it may be left out only when the cases
}                                                    // cover every value: true and false, or every variant

error NotFound { path: Str }
error Permission
error IoError = NotFound | Permission  // sets flatten and widen by themselves
fn open(p: Str) -> own File or IoError { ... return Permission ... return f }   // an error or a value converts by itself
fn check(x: int) -> Nothing or IoError { ... }   // reaching the end is ok(); ok() and err(e) spell it out
fn main() -> Nothing or IoError { ... }        // main may too: an err prints error: and the value on stderr, exit 1

let own f = open(p) orelse e { return e }    // value, or leave: the error is handed up as it is
let n = read(&mut f) orelse e { close(own f); return e }   // with an own value in hand, every early return consumes it first
let n = parse_int(s) orelse 0                // or a fallback value
if let f = open(p) { ... } else e { ... }    // both arms continue
let maybe: ?int = none
let v: ?int = some(3)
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
fn g(p: *[u8]) -> int { return len(p) }          // no number: a slice, which a [N]u8 passes to too (see Slices)
let SIZE = 16                 // N: an integer literal or an ALL_CAPS constant, also mod::SIZE
let CELLS = SIZE * SIZE       // a constant made of constants is one too
struct Board { cells: [CELLS]int }
```

No allocation, no `==`, no own elements. Element indexes past `N` panic, in
`--release` too; a constant one is a compile error.

## Generics

```
struct Pair[A, B] { first: A, second: B }
fn max[T](a: T, b: T) -> T { return if a > b then a else b }
fn top[T](s: *Stack(T)) -> ?T { return s.items.last() }

max(3, 7)                          // T = int, inferred from the arguments
let p = Pair(first = 1, second = "x")   // Pair(int, Str)
let t: Tree(int) = Tree.Leaf(5)    // a written type decides too
let ships = make[Ship](1000)       // explicit type arguments, all of them, when no argument says
let p = pool::make[Pair(int, Str)](8)   // also qualified; x.f[T](y) works too
let a: Array(int) = empty()        // fn empty[T]() -> Array(T): T only in the result, the expected type gives it
```

Each use makes an instance that is checked as if the types were written in;
an error inside one says which (`in get[File], instantiated here`). There are
no constraints: a body that copies `T` works for `int` and is an error for an
own `T`.

## Ownership

`own struct`, `own enum` and `own error` declare types that must be consumed
exactly once on every path: passed with `own x`, returned, stored, or matched
with `own`. `Result` is always own, so every result must be handled. A binding
of an own value is written `let own f = open(p)`, and is writable. Wherever a type is
written, an own one carries the word: `log: own File`, `fn close(own f: own File)`,
`-> own File`, `*own File`; a container is own by what it holds, `Array(own File)`,
`Map(Str, own File)`, `Pool(own Conn)`, and a bare type parameter `T` stays bare.
`File` alone is the error `File is own, write own File`; `own int` is `int is plain, write int`. A parameter's
mode follows its type the same way: `own b: Band` is `Band is plain: write mut b: Band for a writable copy, or b: Band`,
and `own x: T` stays, since `T` may turn out own. A leaf own value
ends with `#unsafe forget(own x)` inside the function that releases it, right
after the extern call that does the releasing.

```
for f in consume(own files) { close(own f) }   // consume an Array of own values
for k, c in consume(own conns) { close(own c) } // a Map of own values the same way
for f in drain(&mut files) { close(own f) } // empty it, keep the array
let old = mem::replace(&mut p.name, own new)     // take an own field out through a pointer
```

## Memory

Everything allocates from the current arena; nothing is freed one by one.

```
let a = Array(int).with_cap(100)    // fixed capacity, push past it panics
mut a.grow(200)                  // the one way to more room: a new buffer, the elements copied over
let g = Array(u8).with_len(1000)    // len = n: n zeroed elements
let m = Map(Str, int).with_cap(64)
let s = String.with_cap(256)
let ships: pool::Pool(Ship) = pool::make(100)   // std/pool: slots with handles, see below
let mut kept: Str = ""            // declared outside, so it lives in the outer arena
arena {                          // a temporary arena, reset at the end
    let tmp = fmt(1)             // allocated in the temporary arena
    set kept = tmp               // error: tmp dies with the block
}
let n = arena { fmt(1) }         // the block's value moves out to the arena around it
```

A function that stores memory through a pointer, into a global or into a buffer it was handed says where
the memory goes, because an arena block it was called in may end before that place does:

```
fn load_assets(app: *mut App, list: *mut Array(Str)) {
    set app.sizes = in(app) [8, 12, 16]           // where *app lives, on the caller's stack too
    push(&mut app.names, in(app.names) fmt("a"))  // where the list's buffer is
    set *list = in(list) load_list("a.txt")       // the whole call allocates there
}
let glyphs = arena { parse(read_file(path)) }     // the block's value moves out; its scratch is gone
```

Without `in(...)` such a store of memory the function just allocated is an error: `fresh memory stored
through app, whose arena this function cannot see: write in(app) fmt(dt)`. A local is in the block its
function was called in; a local of the function that opens a block counts as one block up. A container,
or a pointer to one, goes by its buffer; only a literal or empty one goes by where the container itself is.
A parameter, a value read through a pointer and a literal are not fresh; `clone(x)` is, it allocates in the current arena. `in(dest)` takes a pointer, a global, or an
`Array`, `Slice`, `Map`, `String`, `Str` or `Pool`, and covers the full expression, including an `orelse` fallback; a block the call opens
nests inside the current one. Globals and literals count as depth 0.

`mem::used()`, `mem::peak()`, `mem::allocs()` and `mem::depth()` read the arena counters (bytes in the
current block, the most it held, allocations so far on this thread, the depth), on every build and without
an import; `mem::depth_of(p)` is the depth of the arena `p` points into, -1 outside the arenas; `web::frame()` gives the last frame's `ms`, `bytes` and `allocs`. For time per function use
`perf record -g` on the native binary, which keeps frame pointers and symbols.

Debug builds also check, at run time, every store of memory into a global or
an outer place: a function that puts an inner arena's `Array` into a global
panics with `value from arena depth 1 stored into depth 0 (a global), allocate
it with in(...)`. They fill freed arena memory with `0xDD`. `--release` does neither.

A pointer into a local, like `&x` or `&x.field`, can be passed to calls and
kept in other locals, but returning it or storing it anywhere longer-lived is
a compile error. So is a `Slice` cut from a local `[N]T` (`this is a view of a local array`); one cut from a local
`Array` is fine, its buffer is in the arena.

## Builtins

Every builtin type and function is declared in `std/`, with a doc comment: what it does, when it panics, what it
costs. `pomar api std/array` lists them; read the files for the rest: `std/core.pmr` (the free functions: output, math, `some`, `clone`, ...),
`std/array.pmr`, `std/map.pmr`, `std/str.pmr`, `std/string.pmr`, `std/pool.pmr`, and `std/mem.pmr` (`mem::`). The
declarations are `#builtin`: `pub #builtin fn push[T](a: *mut Array(T), own x: T)` has no body, the compiler
supplies the code, and nothing builtin is ever compiled from source, so the declarations cost nothing per use.
`len(a)` and `a.len()` both work, on every type that declares `len`. The table below is only a summary.

| Containers | `push pop len cap clear get ptr_at ptr_at_mut last swap_remove insert_at remove_at resize`, `mut a.grow(cap)`, `a.slice(i, j)` (a `Slice(T)`; `Slice` has no `push pop cap clear insert_at remove_at swap_remove resize`), `sort(&mut a)` for numbers, Str and types with an `op_cmp`, `sort_by(&mut a, { x, y => x < y })` by a block (heapsort, not stable); `xs.contains(x) index_of sum min_of max_of reverse extend` and the `_where` forms, `stable_sort`, `m.keys() m.values()` (see doc/std.md) |
|---|---|
| Maps | `m[k]` reads a value that must be there (else a panic), `set m[k] = v` puts it, new or not, `set m[k] += 1` and `&mut m[k]` need the key; `put(&mut m, k, v) -> ?V`, `get(m, k) -> ?V`, `get_ptr(&mut m, k) -> ?*mut V`, `has`, `remove`. Own values: `set m[k] = own v` needs a new key (else a panic), `mem::replace(&mut m[k], own v)` swaps, `for k, v in consume(own m)` empties |
| Strings | on `Str`, no import: `trim starts_with ends_with index_of contains count_matches split_once split lines split_whitespace join repeat replace to_upper_ascii to_lower_ascii equal_fold_ascii parse_int parse_float parse_int_base format_int byte_at`, `for p in split_byte(s, c',')`, `is_digit(b)` and friends on a `u8`; `equal as_str as_bytes push_str`; `s.ptr()` (the `*u8`), `s.len()`; a `String` takes them all as `t.trim()` |
| Output | `print println eprintln fmt panic` take values and print them in order: `println("x = ${x} of ${n}")` or `println("x = ", x, " of ", n)`; `with_decimals(x, 3)` sets float digits, `as_hex(n)` prints hex; a struct prints through its module's `op_fmt(x, w: *mut Writer)`, which writes into `w` with `put_str(mut w, s)` and `write(mut w, x)`; `assert(cond)` or `assert(cond, msg)`: a failure lists each part of `cond` that ran, `assert((a + b) == 12)` gives `a + b = 13`, `a = 1`, `b = 12`, a Str in quotes, a long value cut at 200 bytes, `&mut x` and `own x` left out ([errors §7](spec/errors.md)) |
| Values | `some none ok err clone forget replace take_value` |
| Math | `wrapping_add wrapping_sub wrapping_mul min max abs clamp sqrt sin cos tan asin acos atan atan2 hypot floor ceil round pow exp log log2 fmod popcount ctz clz` |
| Conversions | `u8(x) i32(x) f64(x) ...` checked, unless `--unchecked` |
| Unchecked | `#cast(T, v)` (wraps, truncates, pointers) `#bitcast(T, v) #sizeof(T) #unsafe f(...) #unsafe forget(own x) #unsafe mem::move_out(p) #unsafe mem::at(p, i) #unsafe mem::alloc[T](n) #unsafe mem::write(p, own x) #unsafe mem::copy(d, s, n) mem::is_null(p) #unsafe Array(T).from_ptr(p, n)` |
| Str constructors | `#unsafe Str.from_ptr(p, n)`, `Str.from_bytes(b)`, `#unsafe Str.from_cstr(p, maxlen)` (below) |

## Threads and channels

`std/thread` runs a named function of one parameter on a thread of its own. A `Thread(R)` is own, written `own Thread(R)`:
it ends with `join`, which gives the function's result. Channels carry copies between threads. The
full rules are in `doc/spec/threads.md`.

```
import "std/thread"
let own t = thread::spawn(work, Job(id = 1))        // work is a *fn: a name or a value, no closures
let r = thread::join(own t)                         // waits; r is work's result, moved into this arena
thread::spawn(fill, &mut slots[i])                  // a *mut argument, for a thread that writes back
let ch = thread::Channel(Row).make(64, bytes = 8192)  // bytes: room for what queued messages hold
ch.send(row)                                        // a copy; waits while full
let r = ch.recv() orelse break                      // waits while empty; none once closed and empty
ch.try_recv(); ch.close(); ch.len()
for r in ch { }                                     // recv until closed and empty
thread::cpu_count(); thread::atomic_add(&mut n, 1); thread::atomic_load(&n)
```

- The thread allocates in an arena of its own. `join` moves the result out of it, so the result may
  hold memory. Storing the thread's own memory into the caller's panics in a debug build.
- A `Thread` cannot leave the arena block it was spawned in. One spawned with a pointer to a local
  is joined in the same function: keep shared state in arena memory (`Array(int).with_len(n)`) to
  put threads in an `Array`.
- Channel messages are plain values. A `*T` in one is kept, buffers in the sender's arena are copied.
- At most 63 threads run at once. Under `--target wasm`, `spawn` runs the thread to its end at once,
  and a channel that would wait panics with `deadlock`.

## Pools and index overloading

`std/pool` has `Pool(T)`: fixed slots that are reused, named by generational handles. `Pool` and `Handle`
are builtin types and every function in `std/pool.pmr` is a `#builtin fn`: the compiler supplies them, so
a program with a hundred kinds of pool compiles like one with a single kind. Pools do not print, and handles
have no `==`; the file has the full list with the panics.

```
import "std/pool"
let mut ships: pool::Pool(Ship) = pool::make(1000)    // full panics
let h = pool::insert(&mut ships, Ship(hp = 10))       // h: pool::Handle(Ship)
set ships[h].hp -= 1                                  // index_mut
let hp = ships[h].hp                                  // index
let s = pool::remove(&mut ships, h)                   // the value comes back, the slot is reused
ships.has(h)                                          // false once removed; ships[h] now panics: stale handle
ships.len(); ships.cap(); pool::clear(&mut ships)     // clear is for plain elements
a == b                                                // or a.eq(b)
for h, s in ships { }                                 // live slots in order, s is a *Ship
for h, mut s in &mut ships { set s.hp += 1 }          // s is a *mut Ship
ships[h]  pool::index(&ships, h)                      // the same thing; p[h] is the builtin index
for c in pool::free(own conns) { close(own c) }       // a pool of own values is drained like an Array
```

`x[i]` on a user struct or enum is `*index(x, i)`, or `*index_mut(&mut x, i)` when the place is
written (`set`, `&mut`, a write through a field). `for a, b in x` is `each(x)`, and `for a, mut b in &mut x`
is `each_mut(&mut x)`. You write these functions yourself (the builtin `Pool` declares the same four, with
code the compiler supplies):

```
pub fn index[T](p: *Pool(T), h: Handle(T)) -> *T
pub fn index_mut[T](p: *mut Pool(T), h: Handle(T)) -> *mut T
pub fn each[T](p: *Pool(T), body: #block(h: Handle(T), x: *T))
pub fn each_mut[T](p: *mut Pool(T), body: #block(h: Handle(T), x: *mut T))
```

They are found like a dot-call's function: in the module that declares the type, or in the current
module when it takes the type. `Array`, `Map` and `Str` index as before. `let mut` and `*mut` decide
what may be written, as everywhere.

## Str

`Str` is a plain struct declared in `std/str.pmr`, which every program loads
with no import: `pub #builtin struct Str`, a declaration with no fields, because the compiler supplies the layout (a
pointer and a length). Literals, printing,
`len(s)`, `split_byte` and the builtins above work on
it. No program can forge a `Str` from fields: read the
pointer with `s.ptr()` and the length with `s.len()` or `len(s)`, and build one
from bytes you already have with the constructors in that file:

```
let a = #unsafe Str.from_ptr(p, n)    // n bytes at p, no copy, no check: p must stay valid
let b = Str.from_bytes(buf)           // all of buf (an Array(u8), a [N]u8 or a slice), sharing its bytes
let c = Str.from_bytes(buf.slice(2, 6))   // a part of it
let d = #unsafe Str.from_cstr(p, 256) // up to the first nul, looking at 256 bytes at most; a null p is ""
                                      // Str(ptr = p, len = n) is an error: the fields are private
```

### Embedding files

```
let FONT = #embed("data/font.ttf")      // Str of the file's bytes, in read-only data
let cfg = #embed("../cfg/default.txt")  // also fine in a function
```

The path is a string literal, relative to the folder of the `.pmr` file that
holds the `#embed` (absolute paths work too). A missing file is a compile error
naming the resolved path. Binary-safe; `{}` inside the file is data. No copy:
`clone(FONT.as_bytes())` copies into the arena, `FONT.as_bytes()[i]` and `for b in FONT.as_bytes()` read in place.
Costs nothing in programs that do not use it.

## Array and Map

Like `Str`, `Array`, `Map` and `String` are declared in the prelude, in `std/array.pmr`, `std/map.pmr` and
`std/string.pmr`, and every `Array(X)` and `Map(K, V)` is the compiler's builtin type that declaration stands
for: `pub #builtin struct Array[T]`, `pub #builtin struct Map[K, V]`, with no fields, since the layout is the
compiler's and private. `Array(int).with_cap(8)`, `Array(u8).with_len(n)`, `Map(Str, int).with_cap(32)` and
`String.with_cap(64)` are the constructors: `#builtin` functions (`pub #builtin fn with_cap[T](cap: int) ->
Array(T)` and so on) with no body, because the compiler supplies the code. `#builtin` is allowed in `std/` only.
Literals, indexing and every builtin work as ever, and read the buffer with the accessors:

```
let p = a.ptr()              // *T, read-only: any Array, [N]T or slice, also an empty one; s.ptr() on a Str or String
f(&mut a[0])                 // *mut T for C to write into: a let mut Array, not empty
len(a)  a.len()  cap(a)      // a.ptr, a.len, a.cap as fields are private
a.byte_size()                     // len times the element's size, in bytes
a.as_bytes()                 // *u8 for C that takes any data (GL buffers, textures)
mut a.as_bytes_mut()      // *mut u8 for C to fill, as glReadPixels into an Array(f32)
let v = #unsafe Array(int).from_ptr(&xs[0], 3)   // C memory as an Array: len = cap = 3, nothing copied
```

`from_ptr` is declared `pub #unsafe #builtin fn from_ptr[T](p: *T, n: int) -> Array(T)`, and a call is
checked against that signature, so `p` takes a `*T` (write `&x`, not `&mut x`; a `*mut T` value is fine).
Two notations exist only in these declarations: `values: ...` for the arguments of `println` and its kin, and
`#any` for a type that no single type describes (the result of `ok`, which the context decides).

The builtins and `std/` follow one convention: a read-only parameter is never a `*Array(T)`. A function that reads
elements takes `*[T]`, one that writes elements takes `*mut [T]`, only `push pop clear resize insert_at remove_at` and
the like take `*mut Array(T)`, and `cap` stays on `*Array(T)`. A `String` is passed by value where it is only read.
`*Map(K, V)` stays, and so does `*Array(T)` in a generic function that must also work for own elements: a by-value
`Array(own File)` or `Map(Str, own File)` would be consumed by the call, and a slice of own elements does not exist.

## Slices

`Slice(T)` is a view of n elements that something else owns: `{ ptr, len }`, no capacity, no allocation. It is declared in
`std/array.pmr` and written `Slice(T)`, or `*[T]` and `*mut [T]` for a pointer to one (`*[N]T`, with a number or an
`ALL_CAPS` constant in the brackets, is still a pointer to a fixed array).

```
let mut a = [1, 2, 3, 4, 5]
let s = a.slice(1, 3)               // Slice(int) [2, 3], shares a's buffer, bounds-checked
println(sum(s))               // fn sum(xs: *[int]) -> int
let mut w = mut a.slice(1, 3)    // marked: a writable view
set w[0] = 7                        // a is now [1, 7, 3, 4, 5]
s.len  s.ptr  len(s)  s[i]  for x in s  for i, x in s  for p in &s  for mut p in &mut w
clone(s)                             // an Array of its own; sort(&mut w); as_str(bytes); w.byte_size()
s.push(9)                           // error: Slice has no push
```

- **Mutability** is the usual one. `*[T]` and a `let` slice are read-only, `*mut [T]` and `let mut` are writable, and `ptr`
  is a `*T` through a read-only path. `a.slice(i, j)` is read-only; `mut a.slice(i, j)` or `mut p.slice(i, j)` writes.
  A read-only view cannot be put in a `let mut`, a `set`, a container or a `return`.
- **`ptr` and `len` are public fields**: read and `set` them like a struct's. Writing `len` can break the bounds checks
  of that slice, which is the only thing it can break. No `#unsafe`.
- **Conversions** at a `*[T]` parameter: an `Array(T)`, a `[N]T` or a slice; also a `Str` or a `String` when `T` is `u8`.
  So `e.ptr()`, `e.byte_size()`, `e.as_bytes()` and `e.contains(x)` work on a `[N]T` as on an `Array`.
  At `*mut [T]`: a writable source with the mark `&mut a` or `mut p`, a writable `String`, never a `Str`. The callee gets
  its own header, so writing `len` there leaves the source alone; element writes reach the shared buffer.
  By value, an `Array(T)` converts to `Slice(T)` where one is expected (`let s: Slice(int) = a`).
- **A slice is a pointer.** One cut from a local `[N]T` cannot be returned or stored longer than the function, a slice of
  inner arena memory cannot leave its `arena { }` block, and a debug build checks the store of one into a global or
  an outer place like any pointer. `Slice(T)` prints like `Array`: `[1, 2]`.
- Slices of own elements do not exist. `Str.slice` and `String.slice` still give a `Str`; `clone` gives an `Array`.

## Loops and blocks

```
for i in 0..n { }            // excludes n
for i in 0..=n { }           // includes n
for x in arr { }             // copies; for i, x in arr gives the index too; also over a [N]T and a Slice
for mut p in &mut arr { }    // p: *mut T into arr; arr is let mut; `for mut p in mut a` when a is a *mut Array
for p in &arr { }            // p: *T, read-only pointers
for k, v in map { }          // for k, mut v in &mut map gives v: *mut V
for h, s in pool { }         // a user type: its each (each_mut for `mut`: for h, mut s in &mut pool), see Pools and index overloading
for b in s.as_bytes() { }    // a Str is UTF-8, so bytes are asked for by name, s.byte_at(i) for one; for c in s.chars() gives code points; for w in split_byte(s, c',')
// the only writable loop is `for mut p in &mut a`; `for mut p in a`, `for p in &mut a` and `for mut p in &a` are errors
outer: for ... { break outer }
loop { } while c { }

fn each_even(n: int, body: #block(i: int)) {   // a #block function is expanded inline
    for i in 0..n { if (i % 2) == 0 then body(i) }
}
for i in each_even(10) { println(i) }
sort_by(&mut xs, { a, b => a > b })               // a block argument to a builtin
find_first(&xs, { x => x > 8 })                // or to your own #block function
twice({ set n += 1 })                          // no parameters, no =>
```

Ranges count upward. Descending literal bounds are an error; dynamic bounds with start greater than
end produce no iterations. For counting down, use `let mut i = 3; while i > 0 { set i -= 1 }`.
Both bounds are evaluated once. Inclusive ranges safely include the largest integer of their type.

`return` inside a block returns from the function the block is written in.

## Function pointers

`*fn(params) -> R` is the address of a plain function (not inline, generic, extern or `#unsafe`). A
function's name is the value; the parameter names in the type are optional. It is a scalar: keep it
in a local, a field, an array or a global, compare it with `==`, call it with positional arguments.

```
fn double(x: int) -> int { return x * 2 }
fn apply(f: *fn(int) -> int, x: int) -> int { return f(x) }
struct Op { name: Str, run: *fn(x: int) -> int }
let OPS: Array(Op) = [Op(name = "double", run = double)]

let f: *fn(int) -> int = double
println(f(21), " ", apply(double, 4))
for op in OPS { println(op.name, " ", op.run(5)) }   // a field of *fn type is called like a function
let fs: Array(*fn(int) -> int) = [double]
(fs[0])(1)                                               // fs[0](1) would be a call with type arguments
```

No closures: nothing is captured, so `#block` stays the way to hand code its surroundings. A `*fn`
does not cross to C. `thread::spawn` and `web::run` take one: a name or any `*fn` value.

## Modules

One file is one module. `import "lib/geom"` (relative to the project folder,
the main file's folder), `import "../game/world"` (relative to the importing file, for a tool in
`tools/` that uses the game's modules) or `import "std/os"`. A project needs no build file:
`pomar build dir` takes the folder's `main.pmr`, or else its one file that
declares `fn main`, and names the output after the folder. Libraries a module
needs are declared in it with `#library`.

Code for one OS goes in its own file, as in Go: module `sys` is `sys.pmr` plus
`sys_linux.pmr`, `sys_macos.pmr`, `sys_windows.pmr`, `sys_wasm.pmr` (`--target wasm`/`web`)
or `sys_unix.pmr` (linux and macos), whichever exist for the build's `--target` (else the host). The files share private
names and imports, so `sys.pmr` calls a private `fn family()` that each OS file declares.
`import "lib/sys_windows"` is an error; `pomar check file.pmr --os windows` checks another OS's files. Use names as `geom::length(v)`; declarations are
private unless `pub`. `v.length()` finds `length` in the current module or in
the module that declares the type of `v`. An import takes its last path segment as a name, like a declaration;
`import "scenes/scene" as sc` names it `sc` instead (`sc::new()`, `sc::Scene`, `use sc`), so the file may declare
its own `fn scene`. A function of this module named like the prelude's (`get`, `split`, `sum`) does not hide it:
a bare call picks by the first argument's type, so `get(&bag, 0)` is yours and `get(&m, "k")` on a Map the
prelude's. When both take that type, the call is an error: rename yours, or write `str::split` for the prelude's.

## Build constants

`import "std/build"` gives the build as constants: `build::DEBUG`, `RELEASE`, `TEST`, `LINUX`, `MACOS`, `WINDOWS`,
`WASM`, `UNIX`, `CPU_X64`, `CPU_ARM64`, and `OS` and `ARCH` as `Str` for printing. An `if` on them keeps one arm:
the other is still checked, but no code is made for it and the functions only it calls are not compiled.

```
if build::DEBUG { println("frame ", n, " took ", ms, "ms") }   // nothing in --release
println(build::OS, " ", build::ARCH)                     // linux x64
let VERBOSE = build::DEBUG and build::flag("verbose")   // your own constant: an if on it folds too
let BUF = if build::WASM then 1024 else 65536            // sizes a [BUF]u8
fn trace(body: #block()) { if build::DEBUG then body() }    // trace({ dump(x) }) is free in --release, dump too
if build::flag("profile") { set frames += 1 }               // pomar build . --flag profile
```

Conditions fold through `not`, `and`, `or` and global `let`s. A flag is on or off and its name is a string
literal; a `--flag` no `build::flag` asks for is a warning. Code that only compiles on one OS still goes in that
OS's file (see Modules): both arms of the `if` must compile everywhere. A block handed to an inline function
whose only call of it sits in a dead arm is dead too, so the functions only that block calls are not compiled.

`std/log` (`import "std/log"`) prints the local time, a level, the caller's file and line, and the message to
stderr, the level in color when stderr is a terminal (not with `NO_COLOR` set or `TERM=dumb`):

```
log::debug({ fmt("frame ", n, " took ", ms, "ms") })   // debug builds only: in --release the block is gone, and what only it calls
log::info("listening")                             // 14:03:07.124 INFO  main.pmr:8 listening
log::warn(fmt("retry ", i, " of ", max))           // WARN, in yellow
log::fail(fmt(path, " is gone"))                 // ERROR, in red (error is a keyword)
log::set_level(log::Level.Warn)                    // Debug Info Warn Error Off; LOG_LEVEL=warn does the same, this wins
log::set_time(false)                               // no time: output that must not change between runs
log::to_file("app.log") orelse e { }               // append the lines there instead, no color; log::to_stderr() goes back
```

Lines from threads that log at once never mix, on stderr or in the file (up to 4KB a line). The file is opened
for every line, so a crash loses nothing.

## Testing

`pomar test dir|file.pmr` is like `go test`. A test is a top-level `fn test_<name>()` in a `<module>_test.pmr`
file next to `<module>.pmr`, with no parameters and no result, or the result `Nothing or E` (an `err` fails the test).
In a test build only, the `_test` file is part of its module like an OS file: the same private names and imports,
so a test calls private helpers. `foo_unix_test.pmr` and `foo_linux_test.pmr` (OS before `_test`) are read only on
those OSes. Normal builds never read `_test` files, and `import "foo_test"` is an error. A `test_` fn with another
signature is a compile error; `test_` fns outside a `_test` file are ordinary functions.

```
fn test_blank() {                     // in words_test.pmr, for module words
    assert(blank(""), "empty")        // blank is private to words
}
```

With a folder, every module under it that has a `_test` file is tested (the main module too, whose `fn main` is not
run); with a file (`foo.pmr` or `foo_test.pmr`), that module. Several paths (`pomar test a b/c.pmr`) are each built
and run on their own, with one summary at the end; a path that does not build counts as `did not build`. One test
binary is built per path; each test then runs in a process of its own, so a panic or failed `assert` fails that test and the rest still run. Flags: `--run substr` (only
tests whose name contains it; a name is `module.test_x`), `-v` (show the output of passing tests too), `--list`
(print the names, run nothing), `--timeout 30s` (a test running longer is killed and fails with what it printed;
default 10s, `ms`, `s` or `m`, 0 for no limit), and the build flags (`--release`, `--target wasm` runs each test under node,
other `--target`s under qemu or wine like `pomar run`). Output, then `N passed, M failed`, exit 1 on any failure:

```
ok    test_parse
FAIL  test_blank  (0.00s)
    words_test.pmr:2: panic: empty
5 passed, 1 failed
```

A test name is shown without its module unless two modules have a test of the same name.

## Standard library and vendor

The prelude (`std/core`, `std/str`, `std/array`, `std/map`, `std/string`) is in every program; the rest is imported
by path. `pomar api std/x` prints a module's surface, `pomar api std/x name` one name's whole doc. doc/std.md
walks each module with its idioms, the part the signatures cannot show.

| Module | What it is |
|---|---|
| `std/utf8`, `std/unicode` | the encoding, strict as Go's; categories, simple case mapping, grapheme clusters |
| `std/regex` | RE2 syntax, leftmost-first, byte offsets; a backtracker with a step limit, no lookbehind |
| `std/json` | strict RFC 8259: a `Value` tree, a `Writer` that nests with blocks, `encode`/`decode` through `op_to_json`/`op_from_json` |
| `std/bin` | numbers in bytes, le and be, varints; no allocation |
| `std/time` | the monotonic clock as `Instant` and `Duration`, the wall clock, `Date` arithmetic |
| `std/rand`, `std/math` | seeded xoshiro with no global state; constants and functions |
| `std/os`, `std/path`, `std/filepath` | args, files, folders, env, exit, also under wasm; Go's `path` on '/' text, `filepath` on this OS's paths |
| `std/process` | run programs with no shell; pipes are `os::File` values; native only |
| `std/net`, `std/tls`, `std/http` | TCP after Go's `net.Conn`; TLS 1.2 with BearSSL, always verifying; HTTP/1.1 client and server |
| `std/log` | leveled messages on stderr, in colour on a terminal, `LOG_LEVEL` |
| `std/tui` | immediate-mode terminal UIs: widgets draw and return what happened; `examples/tui/` |
| `std/thread`, `std/pool`, `std/web`, `std/build` | see Threads and channels, Pools and index overloading, The browser, Build constants |
| `vendor/sdl`, `vendor/sdl3`, `vendor/raylib`, `vendor/gl`, `vendor/stb` | C bindings: the C name without its prefix in snake_case (`gl::draw_arrays`), a few safe helpers on top; `vendor/gl` runs on WebGL2 under wasm. One example each in `examples/vendor/` |

## The browser

`--target web` compiles as `--target wasm` and writes a folder: `name.wasm`, `pomar.js` (the
runtime), `libs.js`, and `index.html`, a full-window canvas. Serve the folder over http (a
`file://` page cannot fetch the wasm). `println` goes to the console a line at a time, a panic or
a nonzero exit also shows its message on the page, and `os::args()` is the URL's query split at
`&` (`?level=2&fast` is `["level=2", "fast"]`). `std/os` files are an in-memory map: `--preload
p` (a file or a folder, repeatable, a path inside the current folder) is copied into the output
and fetched before `main`, so `os::read_file("data/map.txt")` stays synchronous; `write_file`
writes into the map.

A browser must not block, so a program that animates hands its frame function to `std/web`:

```
import "std/web"
struct Game { x: f64 }
fn frame(g: *mut Game, dt: f64) -> bool {  // dt: seconds since the last frame, 0 the first time
    loop {
        let e = web::poll_event() orelse break
        if e as web::Event.Key { if e.code == web::KEY_ESCAPE then return false }   // false: stop
    }
    set g.x += dt * 10.0
    return true
}
fn main() {
    let mut g = Game(x = 0.0)
    web::run(&mut g, frame)                // nothing after it: in a browser it never returns
}
```

- `web::run(&mut state, frame)` takes the state and a `*fn(*mut S, f64) -> bool`, a name or any
  value of the type, and hands the state to every frame. In a browser it
  returns to the page, which calls `frame` on every `requestAnimationFrame` until it returns
  false. Natively and under `--target wasm` it loops right there, back to back, and returns.
- Every call of `frame` is its own `arena { }` block: what it allocates is gone before the next
  frame. Lasting state lives in the state; allocate with `in(state)` to keep a value there (a debug
  build panics with `allocate it with in(...)` otherwise). The browser keeps `main`'s frame, so a local of `main`
  is a fine state.
- `web::poll_event() -> ?web::Event`, an enum: `Key { code, down, mods }` (the browser's keyCode,
  `web::KEY_LEFT` and friends, `web::MOD_SHIFT` bits), `MouseMove { x, y }`, `MouseButton { button,
  down, x, y }`, `Wheel { dx, dy }`, `Touch { id, phase, x, y }`, `Resize { w, h }`, `Focus: bool`.
  Positions are canvas pixels. The page writes them into a ring of 256 in wasm memory and never
  calls in per event. Natively and under node there are none.
- `web::canvas_size() -> web::Size` (`w`, `h` in device pixels; 0 natively), `web::now() -> f64`,
  `web::frame() -> web::Frame` (`ms`, `bytes`, `allocs` of the frame that ran last).
- JS libraries: `rt/wasm/libs.js` exports a list of `(h) => ({ ...env imports })`, merged into
  the imports an `extern` sees (FFI chapter, section 6); the build copies it and the modules it
  imports next to `pomar.js`.

## FFI

```
#link("abs") extern fn c_abs(x: i32) -> i32
let y = #unsafe c_abs(-3)
#unsafe fn raw(p: *u8) -> int { return int(*p) }   // callers vouch for it: #unsafe raw(p)

#library("SDL2")                         // links SDL2 for every program that imports this module
#library("SDL2", windows = "SDL2.lib")   // a different name on one OS: linux, macos, windows
#library("dl", only = linux)             // only on one OS
#framework("Cocoa", only = macos)        // a macOS framework
```

Own C files are compiled for you, cached, and linked:

```
#c_source("c/stb_impl.c")                                      // relative to this .pmr
#c_source("c/enet/*.c", include = "c/enet/include", define = "X=1", only = linux)
```

The values are library names, never flags; the compiler spells them for the
linker in use (`-lSDL2` for cc, `SDL2.lib` for MSVC). The OS is the `--target`'s,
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
`#unsafe Str.from_ptr(p, n)`, `#unsafe Str.from_cstr(p, maxlen)` or `#unsafe Array(T).from_ptr(p, n)`.

## Panics and the call chain

A panic prints its message at `file:line`, then the chain of calls that led to it,
innermost first, one line per frame with the line of the call:

```
game/world.pmr:40: panic: Pool full
  at game/world.pmr:40 in spawn
  at main.pmr:9 in main
```

Every runtime panic does this: `panic`, `assert`, bounds checks, overflow, division by zero,
conversion checks, the arena depth check, a full `Array`, `Map` or `Pool`, a stale handle,
`orelse panic`. A panic in a thread prints that thread's chain, which ends at its function. A chain longer than 30 frames shows the first 20, `... N more`, and the last 10.
The exit code is the same, 101.

Debug builds keep the chain by default, and it costs nothing while the program runs: the
chain is rebuilt when the panic happens. Natively the runtime walks the frame pointers, then
reads the program's own symbols and line table from `/proc/self/exe` to turn each return
address into a function and a line. `--no-stack-trace` prints no chain. `--release` builds
without it; `--stack-trace` turns it on there too, and compiles the C with `-g
-fno-omit-frame-pointer`, so the C compiler's inlining can merge a small function into its
caller and drop that frame. Under `--target wasm` there is no stack to walk, so a shadow stack
costs a few instructions per call (about a third on a recursive `fib`).

The line of a frame is the statement that holds the call: a call in the second line of a
statement reports the first. A panic in the runtime itself (`arena region exhausted`, an
allocation) has no line of its own, so its innermost frame shows the statement that called it.

Runaway recursion ends in `stack overflow in f` and the chain, not a segfault. Natively the
runtime raises the soft stack limit to 256 MB when the program starts (the depth is the limit
over the frame size: a few million small frames, so a runaway recursion touches that much
memory before it stops) and catches the fault at the end of the stack on a stack of its own.
Under wasm the shadow stack holds 65535 frames and the host's stack is about 8 MB, enough for
65535 frames of up to about 120 bytes, which covers ordinary code; a function with big locals
can still hit node's `RangeError: Maximum call stack size exceeded`.

Inline functions (those with `#block` parameters) have no frame: a panic in one is reported in
the function that called it. Code inlined from another module shows its own location marked
`(inlined)`, then the calling frame.

On macOS the chain shows function names and files without lines (the linker leaves the line
table in the object files), and a stack overflow is a plain segfault. On Windows the main
thread's stack is 256 MB from the link instead, and the overflow is caught in the stack's
reserve; wine 10 cannot deliver that, so there it ends with exit code 1 and no chain. A
stripped executable or one without `/proc` prints no chain.

## Formatting

`pomar fmt` has one style and no options, like `gofmt`. `pomar fmt dir|file.pmr ...` rewrites the files in place
(the default is `.`, folders starting with `.` are skipped) and prints the ones it changed; `--check` only prints
them and exits 1 when there are any; `--stdin` formats standard input to standard output. A file that does not
parse is left alone; found in a folder it is skipped without its errors. Before a file is written the result is parsed again and must hold the same tokens and
comments, so a formatting bug can only refuse a file, never change a program.

- 4 spaces, no tabs, no trailing spaces, one newline at the end. At most one blank line in a row, none after `{` or before `}`.
- One space around binary operators, `=`, `->`, `=>`, after `,` and `:`, inside `{ }`. None inside `( )` and `[ ]`,
  around `.`, `::`, `..` and `..=`, or after a unary operator: `*mut T`, `&mut x`, `?int`, `-x`, `0..n`. `not x`.
- Lines are 120 columns. A list (arguments, parameters, fields, array elements) goes on one line when it fits,
  else one item a line with a comma after every item. A chain of one operator breaks after the operator.
  A last argument that is a struct literal, array or block hugs the call: `push(&mut xs, Ship(` and its fields below.
- A struct, enum or error written with its fields on lines of their own keeps them there, and so does a
  chain written one `.call()` a line.
- A block holding one statement, written on one line, stays on one line when it fits; any other block is a
  statement a line, and `;` go. In an `if` with an `else` every block is expanded, and `else` follows the `}`.
- Arrays written as rows keep their rows, and columns of numbers line up to the right.
- Lined up: trailing comments in a run of lines at one indentation (3 spaces after the longest code), the types of
  fields and enum payloads, the `=` of named arguments in a broken call, the `=` of consecutive globals, and
  the opening braces of match arms. Match arms require braces; `then` is not allowed.
- `//` is followed by a space.

## Doc comments and pomar api

A doc comment is the `//` lines right above a declaration. Write it short and easy to parse: one line is
best, but never drop a fact to save words.

```
// Adds x at the end.
// panics: the Array is full, len == cap
// cost: O(1), no allocation
pub #builtin fn push[T](a: *mut Array(T), own x: T)

// The pieces of s between the non-overlapping occurrences of sep, as slices of s.
// A sep that is not in s gives one piece, s; the empty s gives one empty piece.
// panics: sep is empty
// cost: one Array in the current arena; the pieces share s's bytes
pub fn split(s: Str, sep: Str) -> Array(Str) {
```

- The first line is one sentence: what the thing is or does. `pomar api` shows only it.
- Then any lines of prose: edge cases, what the result shares, how to call it.
- Then `panics:` and `cost:`, one line each, last. `panics:` says when, `cost:` says how much and
  whether it allocates, and where (the current arena, a pool, the C heap). Leave out `panics:` only when it
  never panics, so `grep -n "panics:" std/*.pmr` lists every way std can stop a program.
- A comment above a run of one-line declarations, with no blank line between, serves the whole run:
  constants, overloads, `sin cos tan`.
- A file's module doc is the comment block at its top, followed by a blank line.
- No history, no restating the signature, no "This function...".

`pomar api` prints a module's surface: each pub declaration, its signature on one line (a struct with its pub
fields, an enum with its variants), and the first sentence of its doc, with the `panics:` line beside it.

```
pomar api std/os                 # one module; std/ and vendor/ resolve like an import
pomar api std/os read_file       # one name: the signature and the whole doc
pomar api .                      # every module under a folder
pomar api vendor/gl | grep -i texture
pomar api std/os --all           # private declarations too
```

A `#builtin` constructor is shown as it is called, `Array(T).with_cap(cap: int) -> Array(T)`, since
`with_cap[int](8)` is not a form. Overloads of one name with the same doc line print once, their types
joined: `op_to_json(x: f64 | f32, w: *mut Writer)`. A pub name with no doc shows `(no doc)`; an `extern` with none shows the C
function it binds, `(C: glViewport)`, whose own reference is its doc. A function whose body calls `panic` or
`assert` with no `panics:` line shows `panics: undocumented` (one returning `Never` is exempt). The full suite
fails when std or vendor shows either; user code is never asked. `--os` picks another OS's files, as for
`pomar check`.

This guide is what an agent keeps in its context, so it has a budget the suite checks: under 900 lines. Module
detail goes to doc/std.md, the reasons to doc/spec/, and what a signature and its doc comment can say goes there.

## Limits

The compiler keeps small fixed buffers, so these counts are capped. Going past
one is the error `more than N ... is not supported`.

| What | At most |
|---|---|
| Parameters of a function | 64 |
| Arguments of a builtin like `println` or `fmt` | 32 |
| Parameters of a `#block` | 16 |
| Variables of a `for` | 8 |
| Type parameters, type arguments | 16 |
