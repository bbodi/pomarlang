# Modules

One file is one module. A module is a compilation unit: the backend sees it
once, and the checker needs only the signatures of what it imports.

## 1. Import

```
import "std/array"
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
Imports are not transitive, and cycles are an error:
`net/pool imports net/conn imports net/pool`.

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

Statics initialise in file order: the shared file, then `_unix`, then the
OS file.

`#library`, `#framework` and `#c_source` in an OS file apply on that OS only,
because no other build reads the file. Their `only` and per-OS keys stay for
a library name that differs by OS, where a whole file would be too much.

`pomar check file.pmr --os windows` checks the files of another OS on any
host, Windows included, which has no `--target` yet. It only checks: a build
reads the files of its `--target`.

Any file name ending in one of the suffixes is a file for that OS:
`net_unix.pmr` is the unix file of module `net`, never a module of its own.

## 2. Qualified names

Every use of an imported name is qualified with `::`. Nothing is ever
pulled into the bare namespace.

```
let mut v = geom::origin()
geom::translate(&mut v, 1, 2)
let p = geom::Point(x = 1, y = 2)
let s: pool::Pool(Ship) = pool::make(8)
```

A bare name always means something in the current module or a builtin, so
reading a line never needs the import list.

## 3. Dot-call lookup

`x.f(y)` looks for `f` in two places, in order: the current module, then
the module that declares the type of `x`. Nowhere else.

```
(&mut a).push(1)           // array::push, through Array's module
(mut p).rename("a")        // pool::rename, through Pool's module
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
types, statics, errors. A `pub` function may not mention a private type in
its signature. The fields of a struct are private too: `pub` before a field makes it
public (structs chapter). The error is `name is private to module ships`, with the
module's import name.

## 5. Statics and init

Statics are initialised in declaration order within a module, and modules
are initialised in dependency order, imports first. A static initializer
may call functions. There is no other init hook.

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
| `sys_windows is the windows file of module lib/sys, import "lib/sys"` | 1b |
| `module lib/sys has no file for linux: no sys.pmr, sys_unix.pmr or sys_linux.pmr` | 1b |
| `family already declared in lib/sys.pmr` | 1b |
| `tool_windows.pmr is a file for windows, and this build is for linux` | 1b |
| `push is not declared here, write array::push`   | 2 |
| `no rename for *mut Pool in this module or net/pool` | 3 |
| `pub fn parse uses private type Lexer`     | 4       |
| `name is private to module ships`          | 4       |
