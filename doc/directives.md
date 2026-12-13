# Directives

A word that starts with `#` is a directive: a request to the compiler, never a call. Every one is listed here,
with where it may stand, a short example and the spec section that has the full rules. `grep '#unsafe\|#cast'`
finds every line the checker does not vouch for, so these words are meant to be seen.

<!-- website/scripts/gen_api.py turns this file into the API reference's "Directives" entry: each `###` heading
is one item, the first code block under it is its form, the `See:` line its spec links. -->

## Types and values

### #cast

```
#cast(T, value)
```

An unchecked conversion: it keeps the low bits of an integer (wraps and truncates in every build), and turns a
`*T` into a `*mut T`. `u8(x)` is the checked conversion that panics when `x` does not fit; `#cast` is for
hashes, fixed-point maths and pointers on purpose.

```
let low = #cast(u8, hash)          // the low 8 bits, never a panic
let tag = #cast(int, State.Idle)   // the tag of a variant without payload, as int(State.Idle)
```

See: [ffi §3](spec/ffi.md#3-the-other-unchecked-operations)

### #bitcast

```
#bitcast(T, value)
```

The same bits read as another type of the same size: `#bitcast(u64, x)` is the bit pattern of an `f64`. A
different size is an error.

```
let bits = #bitcast(u64, x)   // x: f64
let back = #bitcast(f64, bits)
```

See: [ffi §3](spec/ffi.md#3-the-other-unchecked-operations)

### #sizeof

```
#sizeof(T)
```

The size of `T` in bytes, an `int` known at compile time. In a generic body it is the instance's.

```
let bytes = n * #sizeof(Vertex)
```

See: [grammar §6](spec/grammar.md#6-expressions)

### #typeid

```
#typeid(T)
```

An `int` unique to the type `T` within one program, numbered from 0 in the order the checker first meets each
type in a `#typeid`, so an `Array` indexed by it is a table keyed by type. It holds for one build only: never
write it to a file. `*T` and `*mut T` differ, `int` and `i64` are one type.

```
fn register[T](allocator: *mut mem::Allocator, r: *mut Registry, name: Str) {
    let i = #typeid(T)
    while r.names.len() <= i { mut r.names.push(mut allocator, "") }
    set r.names[i] = name
}
```

See: [generics §7](spec/generics.md#7-type-ids)

### #enum_count

```
#enum_count(E)
```

The number of variants of the enum `E`, an `int` known at compile time, so it may size a fixed array. The tags
run from `0` to `#enum_count(E) - 1`; payloads do not change the count.

```
enum Dir { North, East, South, West }
let costs: [#enum_count(Dir)]int = [1, 2, 1, 2]
```

See: [enums §2](spec/enums.md#2-the-root-type-is-always-written)

### #uint_for_bits

```
#uint_for_bits(N)
```

A type: the smallest unsigned integer that holds `N` bits, `u8` for 1 to 8, `u16` to 16, `u32` to 32, `u64` to
64. `N` is a compile-time integer as a fixed array's length is; another `N`, or one outside 1 to 64, is an error.
In a generic it follows the instance.

```
struct Mask[plain E] { bits: #uint_for_bits(#enum_count(E)) }   // one byte for an enum of up to 8 variants
```

See: [grammar §4](spec/grammar.md#4-types)

### #tag

```
#tag(value)
```

The tag of any enum value as an `int`, payload or not. `int(v)` only takes a variant without payload; `#tag`
lets an `op::eq` compare tags before payloads.

```
#impl(op::eq) fn equals(a: Event, b: Event) -> bool {
    if #tag(a) != #tag(b) then return false
    if a as Event.Key { if b as Event.Key then return a.value == b.value }
    return true
}
```

See: [enums §2](spec/enums.md#2-the-root-type-is-always-written)

### #packed

```
#packed struct Name { ... }
```

A struct with no padding between its fields, for file formats and binary headers. Its layout is not C's, so it
does not cross an `extern` by value; a pointer to it does.

```
#packed struct WavHeader { tag: [4]u8, size: u32, format: u16 }
```

See: [structs §1](spec/structs.md#1-rules)

## Functions and parameters

### #block

```
name: #block(params) -> R
```

A parameter that takes a piece of code: the call's `{ x => ... }`. The function is inlined at every call and
the block spliced in, so it sees and changes the caller's locals, and `break`, `continue` and `return` in it act
on the caller. It is the last parameter, one per function, and cannot be stored or returned. `for` is a call to
a `#block` function.

```
fn each_line(text: Str, body: #block(line: Str)) {
    for line in text.lines() { body(line.trim()) }
}

each_line(config, { line => set count += 1 })
```

See: [blocks §1](spec/blocks.md#1-block-parameters)

### #text

```
name: #text
```

A parameter that takes text as it is written: a literal, an interpolation, a `Str` or a `String`. It may only
be handed on to output, `fmt`, `assert`, `panic` or another `#text` parameter, so nothing is built or allocated
for it. Like `#block`, it makes its function inline.

```
pub fn warn(message: #text) { eprintln("WARN ", message) }

warn("retry ${i} of ${max}")
```

See: [strings §2](spec/strings.md#interpolation-and-text)

### #caller_location

```
name: SourceCodeLocation = #caller_location
```

A parameter default only. Each call that leaves the parameter out passes its own file and line, so a logger or
an allocator can name the line that asked.

```
fn check(ok: bool, loc: SourceCodeLocation = #caller_location) {
    if not ok { eprintln("failed at ${loc.file}:${loc.line}") }
}
```

See: [functions §2](spec/functions.md#2-calls)

### #decl

```
#decl fn name[T](params) -> R
```

A bodyless declaration of an open function, a hook: other modules implement it for their own types with
`#impl`, and a call picks the implementation by its first type parameter at compile time. The operators are the
`#decl`s of the prelude module `op`; `pomar api std/op` lists them.

```
pub #decl fn size[T](value: T) -> int        // in module measure
```

See: [functions §3c](spec/functions.md#3c-operators-call-functions)

### #impl

```
#impl(module::hook) fn name(params) -> R { ... }
```

An implementation of a `#decl` hook for one type: `op::eq` gives it `==`, `op::add` gives it `+`, `core::fmt`
says how it prints, `json::to_json` how it encodes. The qualifier is written even in the declaring module. The
function keeps its own name and stays callable as one.

```
pub #impl(op::add) fn add(a: V2, b: V2) -> V2 { return V2(x = a.x + b.x, y = a.y + b.y) }
pub #impl(core::fmt) fn format(point: V2, w: *mut Writer) { mut w.write("(${point.x}, ${point.y})") }
```

See: [functions §3c](spec/functions.md#3c-operators-call-functions)

## Unchecked code and effects

### #unsafe

```
#unsafe fn name(...)   #unsafe f(...)   #unsafe let mut g = v   #unsafe set g = v
```

Marks every place the checker does not vouch for. On a declaration, `#unsafe fn` promises less than the checker
does, and `#unsafe let mut` is a global that changes. On a use, it is required for each call to an `extern` or
an `#unsafe fn` (`Str.from_ptr`, `mem::move_out`, `forget`), and for each write to a global `let mut`. It is not
a block and does not nest: one mark per call or write.

```
#unsafe let mut hits = 0           // only for what has no other home

fn record() {
    #unsafe set hits += 1
}

let s = #unsafe Str.from_ptr(p, n)
```

See: [ffi §3a](spec/ffi.md#3a-unsafe-fn), [mutation §6](spec/mutation.md#globals)

### #alloc

```
#alloc fn name(...)   #alloc f(...)   #alloc extern fn name(...)   *#alloc fn(A) -> R
```

The effect of taking memory from the OS: making an arena, spawning a thread. A function that does it is
`#alloc fn`, each call to it carries `#alloc`, and so must the function that makes the call, up to `main` or a
global initializer. An `extern` that allocates in C says so with `#alloc`. Allocating in an arena or heap that
was passed in needs no mark: that is an ordinary `*mut mem::Allocator` argument.

```
#alloc fn main() {
    let mut arena = #alloc mem::Arena.create(1 * mem::MB, name = "setup")
}
```

See: [functions: OS allocation effects](spec/functions.md#os-allocation-effects-and-text-parameters), [memory §1](spec/memory.md#1-arenas-heaps-and-alloc)

## C and JS interop

### #link

```
#link("c_symbol") extern fn name(...)
```

The C symbol an `extern` binds to, when it differs from the pomar name.

```
#link("SDL_CreateWindow") #alloc extern fn create_window(title: *u8, width: i32, height: i32, flags: u32) -> *u8
```

See: [ffi §1](spec/ffi.md#1-extern)

### #export

```
#export fn name(...)
#export("c_symbol") fn name(...)
```

Expose a top-level function to C or wasm. The optional string gives the host its symbol name.

```
#export("pomar_add") fn add(a: i32, b: i32) -> i32 { return a + b }
```

See: [ffi §4](spec/ffi.md#4-exports)

### #library

```
#library("name", linux = "..", macos = "..", windows = "..", only = os)
```

A C library every program that imports this module links, with no build flags. The name is a library name,
never a linker flag; `linux`, `macos` and `windows` give it another name on one OS, `only` keeps the line to one
OS. Under `--target wasm` it is skipped: the host provides the calls.

```
#library("SDL3", windows = "SDL3.lib")
#library("dl", only = linux)
```

See: [ffi §2](spec/ffi.md#2-libraries)

### #framework

```
#framework("Name", only = macos)
```

A macOS framework to link, as `#library` names a library. It applies on macOS only.

```
#framework("Cocoa", only = macos)
```

See: [ffi §2](spec/ffi.md#2-libraries)

### #c_source

```
#c_source("path.c", include = "dir", define = "X=1", only = os)
```

C files of this module that the compiler builds and links: unoptimised in a debug build, `-O2` with
`--release`, for wasm32 under `--target wasm`. The path is relative to the `.pmr` and may be a glob; `include`
and `define` repeat. Objects are cached, so an unchanged file is not compiled again.

```
#c_source("c/stb_impl.c")
#c_source("c/enet/*.c", include = "c/enet/include", define = "HAS_SOCKLEN_T=1")
```

See: [ffi §2a](spec/ffi.md#2a-c-sources)

### #js_source

```
#js_source("file.mjs")
```

A JS library that supplies this module's `extern`s under `--target web` and `--target wasm`, copied into the
page beside the runtime's with its `./` imports. One path, no options; native builds ignore it.

```
#js_source("page.mjs")
extern fn page_show(p: *u8, n: int)    // page.mjs exports it
```

See: [ffi §6a](spec/ffi.md#6a-a-programs-own-js-js_source)

## Files and debugging

### #embed

```
#embed("path")
```

The bytes of a file, read at compile time, as a read-only `Slice[u8]` in the program's data. The path is a
string literal relative to the `.pmr`. `Str.from_bytes(#embed(..))` is text over the same bytes, copying
nothing.

```
let FONT = #embed("data/font.ttf")
let HELP = Str.from_bytes(#embed("help.txt"))
```

See: [strings §2](spec/strings.md#embedded-files)

### #dump

```
#dump expr
```

Prints the expression and each of its parts to stderr, as a failed `assert` does, and has the expression's
value, so the program runs as it would without it: one word to add and to remove. It takes the rest of the
expression; `own`, `mut` and `&` go after it.

```
let y = #dump x * 2
if #dump a > b { ... }
f(#dump own c)
```

See: [errors §7](spec/errors.md#7-panic)

### #debugger

```
#debugger
```

Stops the program in a debugger at this line. With none attached it starts one on the running program
(`$POMAR_DEBUGGER`, else gdb, else lldb) and waits for it; if none comes, the program goes on. On Windows it
stops only in a debugger that is already attached.

```
if n < 0 { #debugger }
```

See: [errors §7](spec/errors.md#7-panic)

## Only in std

### #builtin

```
#builtin fn name(...) -> R   #builtin struct Name[T]
```

A declaration whose code or type the compiler supplies, so `pomar api` can document it: `Array`, `Map`,
`len`, `print`. Only in `std/`, only for names the compiler knows. Two notations exist only here: `values: ...`
for any number of printable values, and `#any` for a type the builtin decides itself.

```
pub #builtin fn Array.with_cap[T](allocator: *mut mem::Allocator, cap: int) -> Array[T]
```

See: [functions §2a](spec/functions.md#2a-builtin-fn)

### #build

```
#build("key")
```

A fact about the build being made: `"debug"`, `"release"`, `"test"`, `"linux"`, and so on. Only `std/build.pmr`
may write it; a program reads `build::DEBUG`, `build::OS` and the rest.

```
import "std/build"

if build::DEBUG { check_invariants(world) }
```

See: [modules §1d](spec/modules.md#1d-build-constants)
