# FFI and unchecked operations

The checker's guarantees stop at the boundary. Every crossing is written so
it can be found.

## 1. `extern`

```
extern fn write(fd: int, buf: *u8, n: usize) -> isize
extern fn host_log(msg: *u8, n: usize)
```

Only these types cross: numeric types, `bool`, pointers to them, and
pointers to `#packed` structs of them. `Str`, `Array`, `Map`, `String`,
unions, and own types do not. Pass a `Str` as `s.ptr` and `s.len()`.

On native an `extern` is a symbol from a linked library. On wasm it is an
import from the host, module `env`, same name. `#link("name")` on the
declaration overrides the symbol name.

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
Values are names, never linker flags: the compiler turns them into the
spelling of the linker in use. `#framework` applies on macOS only.

## 3. Calling

Every call to an `extern` is marked:

```
let n = #unsafe write(1, s.ptr, s.len())
```

`#unsafe` is the only way to call an `extern`. It is not a block and does
not nest: one call per mark.

## 3. The other unchecked operations

| Operation          | Does                                             |
|--------------------|--------------------------------------------------|
| `#cast(T, v)`      | numeric narrowing and `*T` to `*mut T`           |
| `#bitcast(T, v)`   | reinterpret bits, same size only                 |
| `#unsafe forget(own x)` | marks an own value consumed and does nothing |
| `#unsafe f(…)`     | calls an `extern`                                |

Grepping for `#cast`, `#bitcast`, `forget`, and `#unsafe` finds every line
the checker does not vouch for. There is no inline C and no inline
assembly.

## 4. Exports

`pub` on an `extern fn` declaration only makes the declaration visible to
other modules, like any `pub`. Exports to the host are not implemented yet;
they will need their own spelling.

An export in the other direction: a function with that marking is
callable from the host, by name, with the same type restrictions on its
signature. On wasm it is an export; on native an exported symbol.

## 5. Errors

| Message                                        | Section |
|------------------------------------------------|---------|
| `Str cannot cross an extern boundary, pass ptr and len` | 1 |
| `write is extern, write #unsafe write(…)`      | 2       |
| `#bitcast between sizes 8 and 4`               | 3       |
