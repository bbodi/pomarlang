# Tour

Fourteen small programs walking through pomarlang in order, each building only on earlier chapters.

## Before you start

You need the `pomar` command. Install it, then check it:

```sh
sh install.sh            # Linux or macOS; see the top-level README for the options
pomar doctor             # what this install has and lacks, then a hello build
pomar --version
```

Building from a checkout instead: `make`, then run `build/pomar`. An installed copy keeps the tour in
`~/.pomar/<version>/tour` (`~/.pomar/current/tour` for the latest one); a checkout has it at `tour/`.
Run the chapters from that folder:

```sh
pomar run tour/01_values_and_variables.pmr
sh tour/check.sh   # check (--deny-warnings) and run all chapters
```

| File | Covers |
|---|---|
| [01_values_and_variables.pmr](01_values_and_variables.pmr) | `let`, `let mut`, `set`, basic types, operators, checked arithmetic, `${...}` interpolation |
| [02_control_flow.pmr](02_control_flow.pmr) | `if`/`else`, `if x == { ... }`, block expressions, `while`, `for`, fixed arrays |
| [03_functions.pmr](03_functions.pmr) | Functions, defaults, named arguments, dot calls, first-parameter overloading |
| [04_structs_and_enums.pmr](04_structs_and_enums.pmr) | Structs, type constructors, tagged enums, exhaustive matching, `if let ... as` |
| [05_pointers_and_mutation.pmr](05_pointers_and_mutation.pmr) | `*T` and `*mut T`, `&mut` and `mut` call-site marks |
| [06_optionals_and_errors.pmr](06_optionals_and_errors.pmr) | `?T`, error sets `\|`, `T \| E`, `Nothing \| E`, `orelse`, nullable pointers `?*T` |
| [07_memory_and_allocators.pmr](07_memory_and_allocators.pmr) | `#alloc`, `mem::Arena`, `free_all`, `heap::Heap`, `String`, `Array`, `Map`, `std/collections` |
| [08_ownership.pmr](08_ownership.pmr) | Linear `own` types, explicit cleanup across early returns, `temp_begin` / `temp_end` |
| [09_generics.pmr](09_generics.pmr) | `[plain T]`, `[own T]`, and `[T, m]` mutability polymorphism |
| [10_blocks_and_iterators.pmr](10_blocks_and_iterators.pmr) | Inline `#block`, `std/iterator` (`filter_fn`, `fold`, `map_into_array`), `(state, *fn)` callbacks |
| [11_concurrency.pmr](11_concurrency.pmr) | `NoCopy`, `Mutex`, `WaitGroup`, `AtomicInt`, `own Thread[R]`, `own Guard` |
| [12_diagnostics_and_ffi.pmr](12_diagnostics_and_ffi.pmr) | `assert`, `#dump`, `core::fmt` / `json::to_json`, `#unsafe` C FFI |
| [13_operators_and_hooks.pmr](13_operators_and_hooks.pmr) | Operator overloading (`op::add`, `op::mul`, `op::neg`, `op::eq`, `op::cmp`) and `op::index` / `op::each` |
| [14_modules_and_projects.pmr](14_modules_and_projects.pmr) | Imports, `pub`, folder modules, OS suffixes, `_test.pmr`, avoiding import cycles |

## Files and command-line arguments

No chapter reads a file or the command line. Both live in `std/os`: `os::args()` gives the arguments after the
program name, `os::read_file(mut allocator, path)` gives `Array[u8] | os::IoError`. The allocator comes from an arena
as in chapter 7, and the error is handled with `orelse` as in chapter 6:

```pmr
import "std/os"

#alloc fn main() {
    let args = os::args()
    if args.len() < 1 {
        eprintln("usage: io <file>")
        return
    }
    let mut arena     = #alloc mem::Arena.create(1 * mem::MB, name = "main")
    let mut allocator = mut arena.allocator()
    let data = os::read_file(&mut allocator, args[0]) orelse err {
        eprintln("cannot read ${args[0]}: ${err}")
        return
    }
    println("${args[0]}: ${data.len()} bytes")
}
```

Run it with `pomar run io.pmr -- notes.txt`: everything after `--` goes to the program. Writing is
`os::write_file(path, bytes)`. `pomar api std/os` lists the rest, and `std/flag` parses `--name value` options.

## What next

- [doc/guide.md](../doc/guide.md): the whole language on a few pages, read it all.
- [doc/std.md](../doc/std.md): the standard library, with `pomar api std/x` to look a name up from the shell.
- [doc/spec/](../doc/spec/README.md): the reasons behind each rule.
- [examples/](../examples/README.md): 27 complete programs, from a hello world to a ray tracer and a Doom renderer.
- Editor support: `pomar-lsp` for diagnostics, completion and colors; setup for Neovim, Helix and VS Code is in
  [README.md](../README.md#editor--lsp).
