# FFI and unchecked operations

The checker's guarantees stop at the boundary. Every crossing is written so
it can be found.

## 1. `extern`

```
extern fn write(fd: int, buf: *u8, n: usize) -> isize
extern fn host_log(msg: *u8, n: usize)
```

These types cross: numeric types, `bool`, pointers (to numbers, `bool`, pointers, and
plain structs, `#packed` ones included), and a `struct` by value, see 1a. `Str`, `Array`, `Map`,
`String`, `Pool`, unions, optionals, results, own types and `*fn` pointers do not (so there are no
callbacks). Pass a `Str` as `s.ptr()` and `s.len()`. C memory
comes back as a `Str` with `#unsafe Str.from_ptr(p, n)` or `#unsafe Str.from_cstr(p, maxlen)`, and as an
`Array(T)` with `#unsafe Array(T).from_ptr(p, n)` (section 3b). To fill a buffer, allocate it in
pomarlang and pass `mut buf.ptr`: `std/os` reads a file by asking the runtime for its size, allocating
`Array(u8).with_len(n)` and letting C fill it.

On native an `extern` is a symbol from a linked library. On wasm it is an
import from the host, module `env`, same name. `#link("name")` on the
declaration overrides the symbol name.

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

A struct crosses when every field crosses on its own: numbers, `bool`, pointers, a struct that
crosses (nested to any depth), and `[N]T` of a `T` that crosses (C's `float m[16]` inside a
struct). A `[N]T` alone, as a parameter or result, does not cross: C passes arrays as pointers,
so wrap it in a struct. Not accepted: own structs, `Str`, `Array`, `Map`, `String`, `Pool`,
unions, optionals, results, empty structs, and `#packed` structs, whose layout is not C's. The
error names the field: `Body.name: Str can't cross to C`.

The layout is C's with no conversion: fields in declaration order, each at its natural
alignment, the size rounded up to the largest alignment (nested structs and arrays included).
`int` is 64 bits and `usize` 64 bits, so write `i32`, `u32` and so on for C's `int`. A struct
that is only passed by pointer may be `#packed` or hold anything.

Under `--target wasm`, C is built for wasm32, where a pointer is 4 bytes and pomarlang's is 8.
Two rules follow:

- A struct holding a pointer (at any depth) cannot cross by value. Pass a pointer to it.
- A struct crosses by value only to C compiled from a `#c_source` of the same module. An `extern`
  in a module without `#c_source` is a host import, and wasm32 C passes a struct there by
  address (and returns one through a hidden first argument), so the host would not get its fields:
  that is an error. (The check is per module, not
  per symbol: with a `#c_source` in the module, an `extern` the C does not define stays a host
  import and receives the address.)

Varargs and callbacks are not supported.

## 2. Libraries

A module that calls into a C library names it, so every program importing
the module links it with no build flags:

```
#library("SDL2")
#library("SDL2", windows = "SDL2.lib")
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
`#unsafe marks a call to an extern, an #unsafe fn, forget or an unsafe mem:: function`. The body is
checked as usual: a call to another unsafe function inside it needs its own
mark. `for` and `x[i]` call `each` and `index` without a place for the mark,
so those cannot be `#unsafe fn`.

## 3b. Views of C memory

`#unsafe Array(T).from_ptr(p, n)` is an `#unsafe fn` of `std/array.pmr`, written in pomarlang as a struct
literal of `Array`: `p` is a `*T`, `n` an `int`, and the result is an `Array(T)` with `len = cap = n` over
the memory at `p`. Nothing is copied or checked, so `p` must stay valid and hold `n` elements, and the
mark is required (`from_ptr is unsafe, write #unsafe from_ptr(...)`). The other way, a buffer for C to
fill: `a.ptr()` is the read-only `*T`, and it works on an empty Array too; `&mut a[0]` is the `*mut T`
C writes through, bounds-checked, so the Array must not be empty. The fields of `Array` are private. The `Str` equivalents are in the
strings chapter.

## 3. The other unchecked operations

| Operation          | Does                                             |
|--------------------|--------------------------------------------------|
| `#cast(T, v)`      | numeric narrowing and `*T` to `*mut T`           |
| `#bitcast(T, v)`   | reinterpret bits, same size only                 |
| `#unsafe forget(own x)` | marks an own value consumed and does nothing |
| `#unsafe f(…)`     | calls an `extern` or an `#unsafe fn`             |
| `#unsafe set g = v`, `#unsafe &mut g` | writes a global `#unsafe let mut` (mutation chapter, 6) |
| `#unsafe Array(T).from_ptr(p, n)` | an `Array(T)` over C memory         |
| `#unsafe Str.from_cstr(p, maxlen)` | a `Str` up to the nul in C memory   |
| `#unsafe mem::move_out(p)` | the `T` at a `*mut T`, moved out bit for bit |
| `#unsafe mem::at(p, i)` | the address of element `i` from `p`, in elements |
| `#unsafe mem::alloc[T](n)`, `mem::alloc_zeroed[T](n)` | room for `n` values of `T` in the current arena, a `*mut T` |
| `#unsafe mem::write(p, own x)` | `x` moved into the memory at `p`, nothing read or ended |
| `#unsafe mem::copy(dst, src, n)` | `n` elements from `src` to `dst`, overlap allowed |
| `mem::is_null(p)` | is `p` the null pointer (safe, no mark) |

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

## 3c. The `mem::` primitives

Small unsafe operations on raw memory, so a container in std needs no `#cast` arithmetic. They live in the
`mem::` namespace, which needs no import, and every one but `is_null` takes the `#unsafe` mark (without it:
`mem::at is unsafe, write #unsafe mem::at(...)`).

```
mem::at(p, i)               // *T -> *T, *mut T -> *mut T: p + i * #sizeof(T)
mem::alloc[T](n)            // *mut T: room for n values, aligned, in the current arena
mem::alloc_zeroed[T](n)     // the same, every byte 0
mem::write(p, own x)        // p: *mut T. x is moved in; what was at p is neither read nor ended
mem::copy(dst, src, n)      // dst: *mut T, src: *T or *mut T, n elements, memmove: ranges may overlap
mem::is_null(p)             // any pointer: p is 0
```

`alloc` takes its type in brackets, the size is `n` values (a negative `n` panics), and the memory is what
`Array(T).with_cap(n)` gets: arena memory, so a debug build tracks its depth like any other. The arena hands out
zeroed memory, so `alloc_zeroed` is a promise `alloc` does not make. `copy` refuses own elements (they would be
duplicated: move them with `move_out` and `write`) and a negative `n`. `write` is `set *p = x` without the
read of the old value, so an own `x` needs `own`, and a `*T` that points into the stack cannot be written
somewhere that outlives the function. `mem::at` of a pointer to a local is a pointer to a local, as for any call.

The language has no `null` literal: `is_null(p)` is how a pointer is compared with 0, and a null pointer is made
with `#cast(*T, 0)` (vendor/sdl keeps the C API's own).

## 4. Exports

`pub` on an `extern fn` declaration only makes the declaration visible to
other modules, like any `pub`. Exports to the host are not implemented yet;
they will need their own spelling.

An export in the other direction: a function with that marking is
callable from the host, by name, with the same type restrictions on its
signature. On wasm it is an export; on native an exported symbol.

The thread entry gen writes for each `*fn` type `thread::spawn` is called with (threads chapter, section 8) is
the mechanism an export would reuse: a C-callable procedure that calls a pomarlang function with
its normal calling convention.

The one function the host calls today is the frame of `web::run(frame)` (`std/web`): the
argument is a `*fn(f64) -> bool`, a code address the compiler hands to the runtime.
The runtime exports `pmr_web_frame(dt)`, which calls it in an arena block of its own (memory
chapter, section 5).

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
| `expected *fn(f64) -> bool, found *fn(f32) -> bool` | 4 |

## 6. The wasm host and JS libraries

Under `--target wasm` and `--target web` an `extern` without C behind it is an import of module
`env`. `rt/wasm/core.mjs` supplies the runtime's (output, files, time, math, the event ring);
`rt/wasm/host.mjs` runs a program under node with it, and `--target web` writes it, followed by
`rt/wasm/web.mjs`, as `pomar.js`. An import nobody supplies fails when called, not at load.

More imports come from JS libraries. `rt/wasm/libs.js` default-exports an array; each entry is
a function from a handle to an object of imports, merged into `env`:

```
// rt/wasm/libs.js
import gl from './gl.js';
export default [gl];

// rt/wasm/gl.js
export default (h) => ({
    gl_clear(mask) { ctx(h.canvas).clear(mask); },
    gl_shader_source(id, p, n) { ... h.str(p, n) ... },
});
```

`h` is `{ memory, u8, dv, str, canvas }`: `memory()` the `WebAssembly.Memory`, `u8()` and
`dv()` a fresh `Uint8Array` and `DataView` over it (memory can grow, so never keep one), `str(p,
n)` the UTF-8 text of `n` bytes at `p`, and `canvas` the page's canvas, `null` under node.
`pomar.js` and `host.mjs` both import `./libs.js`; the web build copies it, and every module it
imports by a `'./...'` path, next to `pomar.js`. Pointers arrive as numbers (wasm32), `int` and
other 64-bit integers as `BigInt`, `f64` and `f32` as numbers.

