# Modules

One file is one module. A module is a compilation unit: the backend sees it
once, and the checker needs only the signatures of what it imports.

## 1. Import

```
import "std/array"
import "net/pool"
import "net/pool" as np        // rename when two last segments collide
```

The path is relative to the project root, to the std root for `std/`, or to
the vendor root for `vendor/`. `vendor/` holds bindings to C libraries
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

## 2. Qualified names

Every use of an imported name is qualified with `::`. Nothing is ever
pulled into the bare namespace.

```
let mut a = array::new(int, cap = 10)
array::push(&mut a, 1)
let p = pool::Pool { … }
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
`pool::index` whatever the current module declares.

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
| `push is not declared here, write array::push`   | 2 |
| `no rename for *mut Pool in this module or net/pool` | 3 |
| `pub fn parse uses private type Lexer`     | 4       |
| `name is private to module ships`          | 4       |
