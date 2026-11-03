# Modules

One file is one module. A module is a compilation unit: the backend sees it
once, and the checker needs only the signatures of what it imports.

## 1. Import

```
import "std/os"
import "net/pool"
import "net/pool" as np        // rename when two last segments collide
import "../game/world"         // from the importing file's folder
```

The path is relative to the project root, to the std root for `std/`, or to
the vendor root for `vendor/`. A path that starts with `./` or `../` is
relative to the folder of the file that imports it, so `tools/pack.pmr` can
reach `game/world.pmr` with `import "../game/world"`. A module is one module
however it is reached: `"game/world"` from the root and `"../game/world"`
from `tools/` name the same file, and it loads once. `vendor/` holds bindings to C libraries
(`vendor/sdl`, `vendor/gl`, `vendor/sdl3`, `vendor/stb/image`, ...) that ship with the compiler but are not its
standard library, as Odin's `vendor:` collection.
The module is referred to by its last path segment, or the `as` name.
That name is a top-level name of the importing module like a function's or a
type's, so `import "scenes/scene"` and `fn scene()` in one module are
`scene already declared`; `import "scenes/scene" as sc` frees `scene` and the
module is `sc::new()`, `sc::Scene`, `use sc`. The old name is gone:
`scene::new()` is `scene is imported as sc`. `as` works the same on `std/`
and `vendor/` imports (`import "std/json" as j`). One module imported twice
under two names is the same module under both, as two files of a module that
import it are.
The prelude (`std/str`, `std/array`, `std/map`, `std/string`, `std/core`) is in every program
and is never imported: `str::len(s)` and `array::len(a)` work as written, and an import of one is an error.
Imports are not transitive, and cycles are an error:
`net/pool imports net/conn imports net/pool`.

An import costs what the program uses of it. Every module is checked whole,
but only the functions `main` (or the tests, in `pomar test`) can reach are
generated. A function no call and no `*fn` value reaches leaves nothing in
the program, so a module with many functions is as cheap to build as the few
a program calls.

## 1a. Projects

A project is a folder. `pomar build dir` builds the folder's `main.pmr`, or
else its one file that declares `fn main`; two such files is an error that
lists them. Imports resolve from that folder. The output is named after the
folder, in the current directory, as with `go build`. There is no build file:
what a module needs from the system it declares itself, with `#library`
(ffi chapter); choices about one build (`--release`, `--target`, `-o`) stay on
the command line.

## 1b. Files for one OS

A module may be several files: `name.pmr` for every OS, and `name_<os>.pmr`
for one. The suffixes are `linux`, `macos`, `windows`, `wasm` and `unix`
(linux and macos). A build reads the shared file, then the `_unix` file on
linux and macos, then the file for its own OS, and nothing else. The OS is the
`--target`'s (`--target macos-arm64` reads the `_macos` files), else the host's;
`--target wasm` and `--target web` are the `wasm` OS.

```
lib/
  sys.pmr            always
  sys_unix.pmr       linux and macos
  sys_linux.pmr      linux
  sys_windows.pmr    windows
  sys_wasm.pmr       --target wasm
```

```
// sys.pmr
pub fn describe() -> Str { return family() }   // family is declared by each OS file

// sys_unix.pmr
fn family() -> Str { return "unix" }
```

The files of a module are one module: one name table, so private names are
shared between them, one `pub` boundary, one import name. Each OS file
declares the same functions, and an OS that misses one fails with the usual
`family is not declared here`. A name declared in two files is
`already declared in sys.pmr`. Imports belong to the module too: a file may
use an import another file of the module declares, and two files may import
the same module.

The shared file is optional: `sys_linux.pmr` and `sys_windows.pmr` alone are
a module. A module with no file for the OS of the build is an error that
names the files it looked for. A file for one OS is never imported on its
own: `import "lib/sys_windows"` is an error, and so is building
`tool_windows.pmr` on linux. `pomar build dir` skips the files of other OSes
when it looks for `fn main`, so `main_linux.pmr` and `main_windows.pmr` may
both declare it.

Globals initialise in file order: the shared file, then `_unix`, then the
OS file.

`#library`, `#framework` and `#c_source` in an OS file apply on that OS only,
because no other build reads the file. Their `only` and per-OS keys stay for
a library name that differs by OS, where a whole file would be too much.

`pomar check file.pmr --os windows` checks the files of another OS on any
host, Windows included, which has no `--target` yet. It only checks: a build
reads the files of its `--target`.

Any file name ending in one of the suffixes is a file for that OS:
`net_unix.pmr` is the unix file of module `net`, never a module of its own.

## 1c. Build constants

`std/build` holds what one build is, as constants the compiler sets:
`DEBUG`, `RELEASE`, `TEST` (a `pomar test` build), the OS (`LINUX`, `MACOS`,
`WINDOWS`, `WASM`, `UNIX`), the processor (`CPU_X64`, `CPU_ARM64`), and the
names `OS` and `ARCH` as `Str`. The OS is the one section 1b reads files for.
`build::flag("name")` is true when the build was given `--flag name`.

```
import "std/build"

if build::DEBUG { println("frame ", n, " took ", ms, "ms") }
let VERBOSE = build::DEBUG and build::flag("verbose")
let BUF = if build::WASM then 1024 else 65536   // sizes a [BUF]u8
```

An `if` whose condition is one of these, a global `let` made of them, or
those joined by `not`, `and` and `or`, keeps one arm. The other arm is
checked like any code, so it cannot rot in the builds that skip it, but no
code is made for it, and a function only it calls is not compiled. The
conditions have no effects, so nothing is lost. Only the left side of `and`
and `or` decides alone: `f() and false` still calls `f`.

This is not C's `#if`. Every file is one program in every build: a field,
a declaration or code that only compiles on one OS goes in that OS's file
(1b). A debug-only log line is a function with a block, which costs nothing
in `--release`:

```
fn trace(body: #block()) { if build::DEBUG then body() }
trace({ println("pos ", x, " ", y) })
```

A block handed to an inline function is dead when every use of that
`#block` parameter is in a dead arm, or is handed on to another inline
function where it is dead; then what only the block calls is not compiled
either. `std/log`'s `log::debug` is built this way.

A flag is on or off; a value belongs in the program's arguments. The name
is a string literal, so the compiler knows every flag a program asks for,
and a `--flag` nothing asks for is a warning, which catches typos.

## 2. Qualified names

An imported name is qualified with `::`, unless a `use` (2a) brings its
module's names in bare.

```
let mut v = geom::origin()
geom::translate(&mut v, 1, 2)
let p = geom::Point(x = 1, y = 2)
let s: pool::Pool(Ship) = pool::make(8)
```

Without a `use`, a bare name always means something in the current module or a
builtin, so reading a line never needs the import list. With one, it needs only
the `use` lines in scope, at the top of the file or of the block.

## 2a. `use`

```
import "std/math"
import "lib/geom"

use math                                   // the whole module

fn ease(a: f64, b: f64, t: f64) -> f64 {
    return lerp(a, b, smoothstep(0.0, 1.0, t))
}

fn spin(p: geom::Point, turns: f64) -> geom::Point {
    use geom                               // to the end of this block
    let a = wrap_angle(turns * TAU)
    return Point(x = p.x * cos(a), y = p.y * sin(a))
}
```

`use a, b` names modules this module imports, by their import name: the last
path segment or the `as` name. The path stays in the import list, so it is
written in one place.

- **Scope.** At the top level a `use` covers the whole module, every file of it
  (1b), as imports do. In a block it covers the rest of that block.
- **What comes in.** The module's `pub` functions, types and globals. Not its
  private names, and not its own imports: uses are not transitive either.
- **Never `pub`.** A module that imports this one gets nothing from its uses
  (`use is never pub`).
- **Lookup order.** A bare name is a local, then the module's own declaration,
  then a builtin, then a name from the modules used here. A `use` never changes
  what a name already meant. A used module's function named like a builtin
  stays qualified: with `use geom`, `len(v)` is the builtin, `geom::len(v)` is
  geom's.
- **The prelude's names.** A function call by a bare name that both the
  prelude and a used module declare is picked by the first argument's type, as
  `x.f()` would: with `use tui`, `fill(&mut frame, ' ')` is tui's and
  `fill(&mut xs, 0)` the prelude's; when the type decides nothing, the use
  wins. The same goes for the module's own function: with `fn get(b: *Bag, i:
  int)` declared here, `get(&b, 0)` is this module's and `get(&m, "k")` on a
  `Map` is `map::get`. When both take the first argument's type, the call is
  an error that names both, never a silent pick: with `fn split(p: Str)`
  declared here, `split(p)` is an error. Rename this module's function (a
  module cannot name itself), or write `str::split` for the prelude's. The
  type is known when the first argument is a place (a name, field, index,
  `*p` or string literal); any other argument gets its type only from the
  callee, so the two first parameters are compared instead: an error when
  both could take one type, else this module's. A type parameter first takes
  anything, but the prelude's `min`, `max`, `clamp`, `abs`, `as_hex` and the like
  take numbers; `*[T]`, `Array(T)` and `[N]T` count as one kind, as do `Str`
  and `String`. Only calls are checked, not the declaration: `fn split(p:
  Str)` is fine while nothing in its module calls it bare, and other modules
  write `m::split(p)` anyway. `x.f()` is unchanged.
- **No silent pick.** A name both declared in this module and in a used module is
  an error at the `use`. A name in two used modules is an error where it is
  written bare; `geom::add` still works there, so overlapping modules can both
  be used.
- **Only bare names.** Dot-calls (3), operators and indexing look up the way
  they always do.

`use` is not a keyword: a variable may be called `use`. It starts a `use` only
at the start of a declaration or statement, followed by a module name. After
`then` it is an error: there is no block for it to last to the end of.

## 3. Dot-call lookup

`x.f(y)` looks for `f` in two places, in order: the current module, then
the module that declares the type of `x`. Nowhere else.

```
mut a.push(1)           // array::push, through Array's module
mut p.rename("a")        // pool::rename, through Pool's module
fmt::dump(p)               // fmt is neither, stays qualified
```

Builtin types count as declared in a builtin module that is always in
scope, so `a.len()` works without an import. `Str`, `Array` and `Map` are declared in
`std/str.pmr`, `std/array.pmr` and `std/map.pmr`, the prelude: the modules every program
loads without an import, with the three types visible unqualified everywhere. Their
dot-calls find the functions of those modules (`s.ptr()`, `a.ptr()`),
and their fields are private to them (`ptr is private to module array`).

`Type.f(args)` looks `f` up in the module that declares `Type` (functions
chapter, 3b): `geom::Vec2.zero()`, `pool::Pool(Ship).make(8)`.

`x[i]` and `for … in x` on a user type look up `index`, `index_mut`,
`each`, `each_mut` the same way, with the type's own module tried first
(functions chapter, 3a). `std/pool` is the example: `ships[h]` finds
`pool::index` whatever the current module declares. The operators look up
`op_add`, `op_eq` and the rest the same way (functions chapter, 3c).

## 4. `pub`

A declaration is private to its module unless marked `pub`: functions,
types, globals, errors. A `pub` function may not mention a private type in
its signature. The fields of a struct are private too: `pub` before a field makes it
public (structs chapter). The error is `name is private to module ships`, with the
module's import name.

## 5. Globals and init

A `let` at the top of a module is a global, read-only; `#unsafe let mut` is one that changes
(mutation chapter, section 6). Globals are initialised in declaration order within a module, and
modules are initialised in dependency order, imports first. A global's initializer may call
functions, so `let TABLE = build_table()` is computed once at startup and read-only after.

A global named in an initializer is initialised first, whatever the order they are written in. A
function an initializer calls may read a global of the same module declared below it, before that
one's initializer ran: a debug build panics at the read, `global late used before its initializer
ran: move it above the global whose initializer reaches it`; a release build reads its zero bytes.
Only the globals such a function reaches are checked, so the check costs nothing elsewhere. There is no other init hook.

## 6. Compilation

- Parsing a module needs nothing but its text, so every module parses in
  parallel.
- Checking a module needs the `pub` signatures of its imports. The
  compiler extracts signatures in a first pass over every module, then
  checks all module bodies in parallel.
- Each module is one unit for the backend. Nothing across modules is
  inlined by the frontend.
- The name table is per module, so the lookup in section 3 is two hash
  probes.

## 7. Errors

| Message                                    | Section |
|--------------------------------------------|---------|
| `import cycle: net/pool -> net/conn -> net/pool` | 1 |
| `scene already declared: it names an import, give the import another name with as` | 1 |
| `scene is imported as sc: write sc::`      | 1       |
| `sys_windows is the windows file of module lib/sys, import "lib/sys"` | 1b |
| `module lib/sys has no file for linux: no sys.pmr, sys_unix.pmr or sys_linux.pmr` | 1b |
| `family already declared in lib/sys.pmr` | 1b |
| `tool_windows.pmr is a file for windows, and this build is for linux` | 1b |
| `build::flag takes a string literal, the name given to --flag` | 1c |
| `#build is for std/build.pmr: import "std/build" and use build::DEBUG, build::OS, ...` | 1c |
| `pomar: warning: --flag fast, and no build::flag("fast") asks for it` | 1c |
| `push is not declared here, write array::push`   | 2 |
| `nowhere is not an imported module`        | 2a      |
| `scale is declared in this module and in twin: rename this one, or write twin::scale without the use` | 2a |
| `add is in both geom and twin, which are used here: write geom::add or twin::add` | 2a |
| `use is never pub: it brings names into this module, it does not export them` | 2a |
| `use goes in a block, it lasts to the end of the block` | 2a |
| `no rename for *mut Pool in this module or net/pool` | 3 |
| `pub fn parse uses private type Lexer`     | 4       |
| `name is private to module ships`          | 4       |
