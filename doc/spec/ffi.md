# FFI and unchecked operations

The checker's guarantees stop at the boundary. Every crossing is written so
it can be found.

## 1. `extern`

```
extern fn write(fd: int, buf: *u8, n: usize) -> isize
extern fn host_log(msg: *u8, n: usize)
```

These types cross: numeric types, `bool`, pointers (to numbers, `bool`, pointers, and
plain structs, `#packed` ones included), `*#unsafe fn` pointers (1b), and a `struct` by value, see 1a.
`Str`, `Array`, `Map`, `String`, enums, optionals, results, own types and a plain `*fn` do not.
Pass a `Str` as `s.ptr()` and `s.len()`. C memory
comes back as a `Str` with `#unsafe Str.from_ptr(p, n)` or `#unsafe Str.from_cstr(p, maxlen)`, and as an
`Array[T]` with `#unsafe Array[T].from_ptr(p, n)` (section 3b). To fill a buffer, allocate it in
pomarlang and pass `mut buf.ptr`: `std/os` reads a file by asking the runtime for its size, allocating
`Array[u8].with_len(mut allocator, n)` and letting C fill it.

On native an `extern` is a symbol from a linked library. On wasm it is an
import from the host, module `env`, same name. `#link("name")` on the
declaration overrides the symbol name.

A variadic C function (`fcntl`, `open`, `ioctl`, `printf`) cannot be declared `extern`: the
declaration has a fixed prototype, and on Apple arm64 the variadic arguments travel on the stack,
not in registers, so the callee reads garbage. Wrap such a call in a C function with a fixed
prototype (the runtime has `rt_pipe_cloexec` for this reason) and declare that.

## 1a. Structs by value

A `struct` crosses as an argument and as a result, using the platform's C ABI: small ones in
registers, big ones through the hidden return pointer, as the C compiler would. `test/abi.sh` checks
this against the C compiler's own ABI for 138 struct shapes and 36 register-pressure cases, on x86-64
SysV, linux arm64 (qemu), Windows x64 (wine) and wasm32.

```
struct Vec2 { x: f32, y: f32 }
struct Quad { m: [16]f32, id: u16 }          // C: float m[16]; uint16_t id;

#link("b2Body_GetPosition") extern fn body_get_position(b: BodyId) -> Vec2
#link("vec_add") extern fn vec_add(a: Vec2, b: Vec2) -> Vec2
```

A struct crosses when every field crosses on its own: numbers, `bool`, pointers, `*#unsafe fn`, a struct that
crosses (nested to any depth), and `[N]T` of a `T` that crosses (C's `float m[16]` inside a
struct). A `?*T` is a pointer here: it is C's pointer exactly, with `NULL` as its `none`. A C
function that may return `NULL`, or a parameter that takes it, is declared `?*T`, and the caller
handles `none` as anywhere else; a plain `*T` says the C side never gives `NULL`. A `[N]T` alone, as a parameter or result, does not cross: C passes arrays as pointers,
so wrap it in a struct. Not accepted: own structs, `Str`, `Array`, `Map`, `String`,
enums, other optionals, results, empty structs, and `#packed` structs, whose layout is not C's. The
error names the field: `Body.name: Str can't cross to C`.

The layout is C's with no conversion: fields in declaration order, each at its natural
alignment, the size rounded up to the largest alignment (nested structs and arrays included).
`int` is 64 bits and `usize` 64 bits, so write `i32`, `u32` and so on for C's `int`. A struct
that is only passed by pointer may be `#packed` or hold anything.

Under `--target wasm`, C is built for wasm32, where a pointer is 4 bytes and pomarlang's is 8.
Two rules follow:

- A struct holding a pointer (at any depth), a function pointer included, cannot cross by value. Pass a pointer to it.
- A struct crosses by value only to C compiled from a `#c_source` of the same module. An `extern`
  in a module without `#c_source` is a host import, and wasm32 C passes a struct there by
  address (and returns one through a hidden first argument), so the host would not get its fields:
  that is an error. (The check is per module, not
  per symbol: with a `#c_source` in the module, an `extern` the C does not define stays a host
  import and receives the address.)

Varargs are not supported.

## 1b. Function pointers

A C function pointer is a `*#unsafe fn(params) -> R`: C's `int32_t (*)(int32_t)` is
`*#unsafe fn(i32) -> i32`, and `?*#unsafe fn(...)` is the one that may be `NULL`. The type crosses
both ways, as a parameter, a result, a struct field or through a pointer, when every parameter and the
result cross by the rules of 1 and 1a. An own parameter or a `[N]T` alone does not. A plain `*fn` does
not cross: `*fn(i32) can't cross to C, use *#unsafe fn(...)`.

```
#link("SDL_GL_GetProcAddress") extern fn get_proc_address(name: *u8) -> ?*u8
#link("qsort") extern fn qsort(base: *mut u8, n: usize, size: usize, cmp: *#unsafe fn(*u8, *u8) -> i32)

fn by_value(a: *u8, b: *u8) -> i32 { return *#cast(*i32, a) - *#cast(*i32, b) }

let p = #unsafe get_proc_address(name) orelse return
let clear = #cast(*#unsafe fn(u32), p)       // the address C handed out, as a callable type
#unsafe clear(0x4000)
#unsafe qsort(mut #cast(*mut u8, &mut values[0]), 4, 4, by_value)   // a plain fn widens to *#unsafe fn
```

- A call through a `*#unsafe fn` carries the mark: `#unsafe f(x)`, `#unsafe ops.draw(x)`. Without
  it the error is `calling a *#unsafe fn requires #unsafe, write #unsafe f(x)`.
- A pomarlang function goes to C by name, or as any `*fn`: a safe pointer widens to `*#unsafe fn`
  (functions chapter, 9). `none` is `NULL` for a `?*#unsafe fn` parameter.
- `#cast(*#unsafe fn(...), v)` makes one from a `*T` or an integer, and from another `*#unsafe fn`.
  A cast from a pointer or an integer checks the target's parameters and result as an `extern`'s.
  `#cast(*u8, f)` and `#cast(i64, f)` turn any function pointer back into an address, for a C API
  that takes a `void*`.
- Nothing makes a safe `*fn` from an address: `#cast` and `#bitcast` to a `*fn` are errors, so a
  `*fn` is always a pomarlang function's name.
- `#bitcast` from one `*fn` type to another is refused for the same reason: the result would be a
  safe pointer with the wrong signature, and its unmarked call would read the wrong types (on wasm
  it traps). Code that erases a type, such as a `*mut S` state kept as `*mut u8`, stores a
  `*#unsafe fn` and marks the one call: `#bitcast(*#unsafe fn(*mut u8), view)`, then
  `#unsafe view(mut state)`. `std/web.pmr` does this in `run`.
- Under `--target wasm` a function pointer is an index into the module's table. It crosses to C of
  a `#c_source` in the same module. A host import cannot take or return one: there is no `#c_source`,
  so the extern is a host import, and that is an error.

## 2. Libraries

A module that calls into a C library names it, so every program importing
the module links it with no build flags:

```
#library("SDL3")
#library("SDL3", windows = "SDL3.lib")
#library("dl", only = linux)
#framework("Cocoa", only = macos)
```

The first argument is the name on every platform. `linux`, `macos` and
`windows` override it on one OS; `only` restricts the directive to one OS.
A directive in a file for one OS, such as `gl_linux.pmr` (modules chapter, 1b),
applies on that OS only.
Values are names, never linker flags: the compiler turns them into the
spelling of the linker in use. `#framework` applies on macOS only.

## 2a. C sources

A module that needs C of its own, a header-only library's implementation or
glue for a C API, lists the files:

```
#c_source("c/stb_impl.c")                          // a path relative to this module
#c_source("c/enet/*.c", include = "c/enet/include", define = "HAS_SOCKLEN_T=1")
#c_source("c/win_glue.c", only = windows)
```

The compiler builds each file with the C compiler, unoptimised for a debug
build and at `-O2` for `--release`, and for wasm32 under `--target wasm`,
then links the objects with the program. Objects are cached by a hash of the
source, the flags, the compiler and the mode, so an unchanged file is not
compiled again; the files compile in parallel. `include` and `define` may be
repeated; `only` takes an OS. A header-only library needs a two-line `.c`
file that defines its implementation macro and includes the header.

## 3. Calling

Every call to an `extern` is marked:

```
let n = #unsafe write(1, s.ptr(), s.len())
```

`#unsafe` is the only way to call an `extern`. It is not a block and does
not nest: one call per mark.

### Allocation effects at the C boundary

An extern that may allocate process memory carries `#alloc`. An unmarked extern promises that it does not allocate. The compiler trusts this declaration because it cannot inspect C. There is no `#noalloc` marker.

```
#link("SDL_CreateWindow") #alloc extern fn create_window(title: *u8, width: i32, height: i32, flags: u32) -> *u8
#alloc fn setup(title: *u8) -> *u8 {
    return #alloc #unsafe create_window(title, 800, 600, 0)
}
```

Both marks are required: `#unsafe` acknowledges the foreign call and `#alloc` acknowledges allocation outside the arenas and heaps. Only an `#alloc` function or a global initializer may make the call. Prefer caller-owned buffers for operations used in ordinary run loops. C allocations are outside `mem::print_usage()` accounting.

## 3a. `#unsafe fn`

A function can promise less than the checker does and say so in its
declaration. Every call to it carries the same mark as an `extern` call:

```
pub #unsafe fn from_ptr(p: *u8, n: int) -> Str { ... }

let s = #unsafe from_ptr(p, n)
let t = #unsafe str::from_ptr(p, n)     // qualified
let u = #unsafe q.next()                // dot-call
```

It may be `pub`, generic, and in any module. A call without the mark is the
error `f is unsafe, write #unsafe f(...)`; the mark on a safe function is
`#unsafe marks a call to an extern, an #unsafe fn, a *#unsafe fn, forget or an unsafe mem:: function`. The body is
checked as usual: a call to another unsafe function inside it needs its own
mark. `for` and `x[i]` call `op::each` and `op::index` without a place for the mark,
so those cannot be `#unsafe fn`.

## 3b. Views of C memory

`#unsafe Array[T].from_ptr(p, n)` is an `#unsafe fn` of `std/array.pmr`, written in pomarlang as a struct
literal of `Array`: `p` is a `*T`, `n` an `int`, and the result is an `Array[T]` with `len = cap = n` over
the memory at `p`. Nothing is copied or checked, so `p` must stay valid and hold `n` elements, and the
mark is required (`from_ptr is unsafe, write #unsafe from_ptr(...)`). The other way, a buffer for C to
fill: `a.ptr()` is the read-only `*T`, and it works on an empty Array too; `&mut a[0]` is the `*mut T`
C writes through, bounds-checked, so the Array must not be empty. The fields of `Array` are private. The `Str` equivalents are in the
strings chapter.

## 3. The other unchecked operations

| Operation          | Does                                             |
|--------------------|--------------------------------------------------|
| `#cast(T, v)`      | unchecked numeric and pointer conversions, `*#unsafe fn` included (1b) |
| `#bitcast(T, v)`   | reinterpret a scalar value as a scalar of the same size |
| `#unsafe forget(own x)` | marks an own value consumed and does nothing |
| `#unsafe f(…)`     | calls an `extern`, an `#unsafe fn` or through a `*#unsafe fn` |
| `#unsafe set g = v`, `#unsafe &mut g` | writes a global `#unsafe let mut` (mutation chapter, 6) |
| `#unsafe Array[T].from_ptr(p, n)` | an `Array[T]` over C memory         |
| `#unsafe Str.from_cstr(p, maxlen)` | a `Str` up to the nul in C memory   |
| `#unsafe mem::move_out(p)` | the `T` at a `*mut T`, moved out bit for bit |
| `#unsafe mem::at(p, i)` | the address of element `i` from `p`, in elements |
| `#unsafe mem::alloc[T](mut allocator, n)`, `mem::alloc_zeroed[T](mut allocator, n)` | room for `n` values of `T` in the supplied allocator, a `*mut T` |
| `#unsafe mem::write(p, own x)` | `x` moved into the memory at `p`, nothing read or ended |
| `#unsafe mem::copy(dst, src, n)` | `n` elements from `src` to `dst`, overlap allowed |
| `mem::is_null(p)`, `mem::null[T]()`, `mem::no_addr()` | the null pointer by hand, for the code that still has one: a warning, as a pointer that may be absent is a `?*T` |

Grepping for `#cast`, `#bitcast`, `forget`, `move_out`, and `#unsafe` finds every line
the checker does not vouch for, every write to a global included (mutation chapter, section 6). There is no inline C and no inline
assembly.

`mem::move_out(p)` is a builtin in the `mem::` namespace, which needs no
import. `p` is a `*mut T` and the result is a fresh `T`, own if `T` is own: the
checker treats it like any returned value. The memory at `p` is left as it is
and the caller promises never to use it as a value again (write a new one
over it, or leave it). This is how a container takes an element out of raw
storage. Without the mark it is the error `mem::move_out
moves a value out without checks, write #unsafe mem::move_out(p)`.

### Pointer casts and aliasing

A cast between pointer types preserves the address. A typed load or store through it must use the
type of the live object there (including a field or array element) and satisfy its alignment.
This rule applies whether the cast is dereferenced immediately, saved, or passed to a function.
Several pointers to the same type may alias, including `*T` and `*mut T`. A callback can take
an opaque state pointer as `*u8` and cast it back to the original pointer type.

`u8` is the byte-aliasing type. A `*u8` or `[]u8` can read any live object's representation,
and a writable byte pointer or slice can change its bytes. The bytes must form a valid value
of the object's type when it is next read as that type.

For a `word: u32`, reading `*#cast(*f32, &word)` has undefined behavior. Use
`#bitcast(f32, word)` to obtain the float value. To copy a representation into a separate
object, pass byte pointers to `mem::copy`. The count then measures bytes.

```
let mut number: f32 = 0.0
#unsafe mem::copy(mut #cast(*mut u8, &mut number), #cast(*u8, &word), #sizeof(f32))
```

An arena reset or a free ends the lifetime of the allocations it releases. A new allocation
at the same address may hold a different type. Raw storage here means allocator-backed memory
with room and alignment for `T`. In a fresh allocation, or after the previous value's lifetime
ends, `mem::write` can initialize a `T`. Copying the complete representation of a live plain
`T` into that storage can also initialize a `T`.

A local `[N]u8` keeps its declared type across `mem::write` and `mem::copy`, even if its
address is aligned for `T`. Dereferencing a pointer cast from the byte array to an unrelated
`*T` has undefined behavior. To recover a plain `T` stored as bytes, copy its complete
representation into a separate `T` as in the example above.

## 3c. The `mem::` primitives

Small unsafe operations on raw memory, so a container in std needs no `#cast` arithmetic. They live in the
`mem::` namespace, which needs no import, and every one but `is_null` and `null` takes the `#unsafe` mark (without it:
`mem::at is unsafe, write #unsafe mem::at(...)`).

```
mem::at(p, i)               // *T -> *T, *mut T -> *mut T: p + i * #sizeof(T)
mem::alloc[T](mut allocator, n)            // *mut T: room for n values, aligned, in the supplied allocator
mem::alloc_zeroed[T](mut allocator, n)     // the same, every byte 0
mem::write(p, own x)        // p: *mut T. x is moved in; what was at p is neither read nor ended
mem::copy(dst, src, n)      // dst: *mut T, src: *T or *mut T, n elements, memmove: ranges may overlap
mem::is_null(p)             // any pointer: p is 0. A warning: declare p a ?*T and write p == none
mem::null[T]()              // *mut T: the pointer that is 0. A warning: write none
```

`alloc` takes its type in brackets, the size is `n` values (a negative `n` panics), and the memory is what
`Array[T].with_cap(mut allocator, n)` gets: memory from the supplied allocator. Both `alloc` and
`alloc_zeroed` return zeroed memory. Debug builds record pointer stores into arena and heap memory. `clone` refuses own elements (they would be
duplicated: move them with `move_out` and `write`) and a negative `n`. `write` is `set *p = x` without the
read of the old value, so an own `x` needs `own`, and a `*T` that points into the stack cannot be written
somewhere that outlives the function. `mem::at` of a pointer to a local is a pointer to a local, as for any call.

The language has no `null` literal and a `*T` is never null. A pointer that may be absent is a `?*T`: it is the
pointer itself with `none` as C's `NULL`, so it costs nothing and crosses to C, and `if let`, `orelse` and
`== none` handle it as they do any optional. `mem::is_null` and `mem::null` remain for code not yet moved, with
a warning that names the form. Memory that was only zeroed still reads as a null `*T` in a struct field declared
`*T`: declare such a field `?*T`.

## 4. Exports

Mark a top-level function with `#export` to call it from C using its pomar name.
`#export("c_name")` gives the host a different name. The name must be a C identifier
and unique across the program's modules. The runtime reserves `main`, `pomar_main`, `pmr_entry`,
`pmr_init`, `pmr_start` and `pmr_trace_info`. `pub` independently controls visibility to pomar callers.

```
#export fn add(a: i32, b: i32) -> i32 { return a + b }
#export("twice") fn double_value(x: int) -> int { return x * 2 }
```

The C declarations are `int32_t add(int32_t, int32_t)` and `int64_t twice(int64_t)`.
Exported functions take concrete, non-generic signatures. Their parameters and results
follow the `extern fn` rules in sections 1 and 1a, including plain structs by value.
A `#block` or `#text` parameter makes a function inline and prevents export.

The first host call initializes the runtime once, including when several threads call
at the same time. Module globals already hold their compile-time values. Pomar callers
use the ordinary function directly.

Build a file or directory with `pomar build path --archive` for a PIC static library
(`libname.a`, or `name.lib` with MSVC). It contains the pomar objects, the runtime and
any `#c_source` objects. Link the host with the external libraries those objects use.
Use `--shared` for `libname.so` on Linux or Android, or `libname.dylib` on macOS.
Both modes accept a library with at least one exported function and no `fn main()`.
Check such a file directly with `pomar check file.pmr`.
A library that defines `fn main()` also provides `int pomar_main(int argc, char **argv)`.
The entry point cannot carry `#export`. An imported module's `pub fn main` is an ordinary
function and may use `#export("my_main")` to give it a C name.
Under `--target wasm` or `web`, the module exposes each exported function by its C name.

## 5. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `Str cannot cross an extern boundary, pass ptr and len` | 1 |
| `write is extern, write #unsafe write(…)`      | 2       |
| `from_ptr is unsafe, write #unsafe from_ptr(…)` | 3a     |
| `ptr is private to module array` | 3b |
| `#bitcast between sizes 8 and 4`               | 3       |
| `Body.name: Str can't cross to C`              | 1a      |
| `Wire can't cross to C, #packed does not match C's layout` | 1a |
| `[4]f32 can't cross to C by value, put it in a struct` | 1a |
| `Span holds a pointer, so it can't cross to C by value under --target wasm ...` | 1a |
| `a function takes one #export directive` | 4 |
| `#export marks a fn declaration` | 4 |
| `#export cannot be combined with #decl, #impl or #builtin` | 4 |
| `#export marks a top-level fn, not a type function` | 4 |
| `#export function id cannot be generic` | 4 |
| `an #export function cannot take a #block or #text` | 4 |
| `Nothing cannot be a parameter of an #export function` | 4 |
| `#export name "bad-name" must be a valid C identifier` | 4 |
| `#export name "main" is reserved by the runtime` | 4 |
| `duplicate #export symbol "add"` | 4 |
| `fn main cannot be marked #export` | 4 |
| `a library has no #export fn and no fn main()` | 4 |
| `Vec2 can't cross by value on #export add under --target wasm` | 1a, 4 |
| `expected *fn(f64) -> bool, found *fn(f32) -> bool` | 4 |
| `*fn(i32) can't cross to C, use *#unsafe fn(...)` | 1b |
| `*#unsafe fn(Str) -> int: Str can't cross to C` | 1b |
| `calling a *#unsafe fn requires #unsafe, write #unsafe f(x)` | 1b |
| `#cast cannot produce a safe *fn(i32) -> i32; write #cast(*#unsafe fn(i32) -> i32, ...) and call it with #unsafe` | 1b |
| `#bitcast cannot produce a safe *fn; use #cast(*#unsafe fn(...), ...)` | 1b |
| `*#unsafe fn(i32) -> i32 can't cross to host_sort under --target wasm: no #c_source in this module, so it is a host import` | 1b |

## 6. The wasm host and JS libraries

Under `--target wasm` and `--target web` an `extern` without C behind it is an import of module
`env`. `rt/wasm/core.mjs` supplies the runtime's (output, files, time, math, the event ring);
`rt/wasm/host.mjs` runs a program under node with it, and `--target web` writes it, followed by
`rt/wasm/web.mjs`, as `pomar.js`. An import nobody supplies fails when called, not at load.

More imports come from JS libraries: the runtime's, listed in `rt/wasm/libs.js`, and a program's
own, named by `#js_source` (6a). `rt/wasm/libs.js` default-exports an array; each entry is a
function from a handle to an object of imports, merged into `env`:

```
// rt/wasm/libs.js
import webgl from './webgl.mjs';
export default [webgl];

// rt/wasm/webgl.mjs, shortened: vendor/gl's imports on the canvas's WebGL2 context
export default (h) => ({
    pomar_glClear(mask) { h.canvas.getContext('webgl2').clear(mask); },
    pomar_glShaderSource(s, count, strs, lens) { ... h.str(p, n) ... },
});
```

An import's name is the extern's link name: `vendor/gl` links `pomar_glClear`, and `webgl.mjs` also
exports each one as plain `glClear` for a program's own `#link("glClear")` extern.

`h` is `{ memory, u8, dv, str, canvas, exports }`: `memory()` the `WebAssembly.Memory`, `u8()` and
`dv()` a fresh `Uint8Array` and `DataView` over it (memory can grow, so never keep one), `str(p,
n)` the UTF-8 text of `n` bytes at `p`, `canvas` the page's canvas, `null` under node, and
`exports()` the instance's exports once it is made, so a library can call a function a `#c_source`
file exports (`__attribute__((export_name("name")))`).
`pomar.js` and `host.mjs` both import `./libs.js`; the web build copies it, and every module it
imports by a `'./...'` path, next to `pomar.js`. Pointers arrive as numbers (wasm32), `int` and
other 64-bit integers as `BigInt`, `f64` and `f32` as numbers.

Hook lookup happens during compilation. An implementation has the same calling convention as an ordinary function with its signature.

### 6a. A program's own JS: `#js_source`

```
#js_source("page.mjs")                                // a path relative to this module
extern fn page_show(p: *u8, n: int)                   // an import page.mjs supplies

// page.mjs
export default (h) => ({
    page_show(p, n) { if (typeof document !== 'undefined') document.title = h.str(p, n); },
});
```

A module names a JS library of its own, with the same contract as an entry of `rt/wasm/libs.js`,
at the top level beside `#library` and `#c_source`. It takes one path and no options. A missing
file is an error on every target; native and Android builds ignore the directive otherwise. An
`extern` behind it is still a host import, so a struct does not cross by value (1a).

`--target web` writes the runtime's `libs.js` as `libs_rt.js` and makes a `libs.js` that lists it
first, then the program's libraries in the order the directives are met:

```
import rt from './libs_rt.js';
import p0 from './js/0/page.mjs';
export default [...rt, p0];
```

Each source folder is copied to `js/<k>/`, `k` counting the folders from 0, with every module a
copied file imports by a `'./...'` path, at the same place under it. Two sources of one folder
share it, and a helper both import is one module. A `'../'` import is an error: the page serves only
its folder. A library later in the list replaces an import of the same name from one before it, the
runtime's included. A program without `#js_source` gets the runtime's `libs.js` as it is.

`--target wasm` writes `prog.libs.mjs` beside `prog.wasm`, importing each source by its `file://`
URL; `host.mjs` adds those libraries after the runtime's. `pomar run` and `pomar test` remove it
with the program. Under node `h.canvas` is `null` and there is no `document`, so a library that
touches the page checks first, as above.
