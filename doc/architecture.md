# Compiler architecture

C99, one binary, tinygen as the backend. Everything is arrays indexed by
small integers. No tree of heap nodes, no hash map on the hot path, no IR
of our own between the AST and tinygen.

## 1. Pipeline

```
files ──lex──▶ tokens ──parse──▶ nodes ──collect──▶ decls
      ──signatures──▶ types ──check──▶ side tables ──gen──▶ tinygen ──▶ .o
```

| Pass        | Unit       | Reads                       | Writes                          |
|-------------|------------|-----------------------------|---------------------------------|
| lex         | module     | bytes                       | `Tok[]`, line starts            |
| parse       | module     | `Tok[]`                     | `Node[]`, `extra[]`             |
| collect     | module     | top-level nodes             | `Decl[]`, module name table     |
| signatures  | program    | decls, in import order      | `Type[]`, decl types            |
| check       | function   | nodes, types                | `node_type[]`, `node_ref[]`, flags, errors |
| gen         | function   | nodes, side tables          | tinygen calls                   |
| write       | worker     | tinygen module              | object file                     |

The front end, lex to check, runs on one thread. Gen runs on up to 16
worker threads, more as the program grows (`gen_program`): each worker
owns a tinygen module, generates its share of the functions and writes
one object. The workers only read the tables the front end filled, the
interner too; what they share they take under a lock (section 15).

## 2. Core ids

```c
typedef u32 StrId, TypeId;   /* tokens, nodes, declarations and modules are plain u32 indexes */
#define NONE 0xffffffffu
```

Every reference between tables is such an index. Equality of names and of
types is an integer compare.

## 3. Strings

One global interner (`intern`, util.c). `StrId` is an index into chunked
tables of pointers and lengths (`str_of`, `str_len`, inline in common.h).
It is filled by the lexer, so later passes compare ids.

## 4. Tokens

```c
typedef struct { u8 kind; u8 pad; u16 mod; u32 off; } Tok;   /* 8 bytes */
```

`mod` is the token's file and `off` a byte offset into its source. Length is recomputed when
needed (identifiers and literals are re-lexed on demand, which is rare:
error messages and literal values). Identifiers carry their `StrId` in a
parallel array `tok_str[]`, filled by the lexer. Line and column come from
a binary search in `line_start[]`, only when printing an error.

The newline rule lives in the lexer: it emits `TOK_NL` unless the previous
token is in the continuation set (grammar chapter).

## 5. Nodes

```c
typedef struct {
    u8  kind;      /* N_*, listed in ast.h with what each kind keeps in a, b and aux */
    u8  flags;     /* F_*: own / mut marks, let mut, pub, ...; some share a bit, each on its own kinds of node */
    u16 aux;       /* small payload: binop, numeric type, arg count */
    u32 tok;       /* for errors and for the identifier's StrId */
    u32 a, b;      /* meaning per kind: child node, or extra range */
} Node;            /* 16 bytes, four to a cache line */
```

One global `Node nodes[]` and `u32 extra[]`. A node with a fixed shape
puts its children in `a` and `b`. A node with a list (call args, block
statements, struct fields, match arms) stores `a = start, b = count` into
`extra[]`, which holds `NodeId`s.

**Post-order.** The parser appends a node after its children, so the
subtree of node `n` is the contiguous range `[first_child(n), n]`. Walking
a subtree is a loop over a range. The root of a function body is the last
node of that function.

Types in source (`*mut Array[int]`) are nodes too, kind `N_TY_*`,
resolved to a `TypeId` by the signatures or check pass and stored in
`node_type[]`.

## 6. Declarations

```c
typedef struct {
    u8  kind;      /* D_FN, D_EXTERN, D_TYPE, D_STATIC, D_IMPORT, D_LOCAL, D_PARAM, D_BLOCKPARAM */
    u8  shared;    /* fn: others in its module share its name, told apart by first parameter type */
    u16 flags;     /* DF_*: pub, mut, inline (has #block), generic, instance, ... */
    u16 mod;
    StrId name;
    u32 node;
    TypeId type;   /* fn signature type, struct type, static's type */
    u32 aux, aux2; /* fn: its Sig, and the builtin id; import: the module; local: its ownership path */
    u32 tok;
} Decl;
```

One global `Decl decls[]`. Lookup by `(module, name)` is one open-addressing
hash table (`module_lookup`, check.c), filled by collect. Locals and
parameters are decls too, appended during check.

## 7. Types

```c
typedef struct {
    u8  kind;        /* TY_*: the int kinds, bool, Str, ptr, array, map, opt, result, struct, enum, ... */
    u16 flags;       /* TF_*: OWN, HOLDS_MEM, HAS_MUT, PACKED, ... */
    u32 count;       /* fields, variants, members, params */
    u32 size, align;
    TypeId a, b;     /* pointee, element, key/value, ok/err, return */
    u32 fields;      /* the fields, variants or params: count entries of tfields[] from here */
    u32 decl;        /* for nominal types */
    StrId name;
    u32 tag, payload_off, targs;
} Type;
```

One global `Type types[]`. Structural types (`*mut T`, `Array[T]`, `?T`,
`T | E`, `#block(...)`) are interned through a small hash on
`(kind, a, b)`, so each exists once and `TypeId` equality is type
equality. Nominal types are created by their declaration.

The three flags the spec leans on, `TF_OWN`, `TF_HOLDS_MEM`, `TF_HAS_MUT`, are
computed from the type's parts by `type_layout` (types.c), along with size and
alignment, the first time they are needed: laying out a struct lays out its
field types first, and a type met again while still being laid out is a cycle.

Error tags are numbered globally in the signatures pass. An error set type
keeps its members in `tfields[]`; widening checks that each member of the
smaller set is in the larger (`errset_contains`).

## 8. Check

One recursive walk per function body. For each node it computes and
stores:

| Table              | Per   | Holds                                  |
|--------------------|-------|----------------------------------------|
| `node_type[]`      | node  | `TypeId` of the expression or place    |
| `node_ref[]`       | node  | the decl an identifier resolved to, or a builtin id |
| `node_cfl[]`       | node  | `C_*` flags for gen: implicit address, read-only, inline call, folded constant, ... |
| `conv_of(n)`       | node  | the type the value converts to, or `NONE`: a map, as one node in fifty has one, and `C_CONV` marks those |
| `node_aux[]`       | node  | a per-kind extra: a record in `extra[]`, a narrowed payload's offset, ... |

And carries on the stack, not in tables:

- **Scope**: a stack of `(StrId, DeclId)` for locals, searched backwards.
  Stack-origin tracking prevents pointers and views of local arrays from escaping their frame.
- **Readonly bit**: passed down while typing a place (mutation chapter).
- **Ownership state**: the path tree of the function, built when the
  function's locals are declared, and one bitset `uint64_t live[N]`.
  Fork: copy the bitset. Join: compare. Scope exit: mask and test.
- **Loop and label stack**: for `break`/`continue` targets.

**Inline functions.** A call to a function with `#block` parameters does
not copy nodes. The checker enters the callee's body with an
*environment*: callee parameter decls bound to the caller's argument
nodes, and the `#block` parameter bound to the caller's block node. When
the walk reaches `body(x)` inside the callee it walks the caller's block
node with the block parameters bound to the call's arguments. The
callee's `node_type[]` was already filled by its own check, so this walk
only runs the ownership and control-flow rules, which are stateful per
call site. `break` depth and `return` resolve against the environment's
owner, the caller.

Errors print as they are found (`error_at`, util.c); the library (pomarc.c)
collects them in `diags` instead. The messages are the ones in the spec tables, exact.

## 9. Gen

One walk per function, emitting tinygen calls as it goes. There is no
other IR.

| Language                    | tinygen                                        |
|-----------------------------|------------------------------------------------|
| local, parameter            | `tyg_local_new`, `tyg_param`                   |
| place                       | `tyg_addr` through `tyg_at_local/val/sym`, `tyg_at_field`, `tyg_at_elem` |
| read of a scalar            | `tyg_load`; aggregate reads stay addresses     |
| `set`                       | `tyg_store` or `tyg_copy`                      |
| `if`, `if … then`           | `tyg_if`/`tyg_else`/`tyg_endif`, `tyg_select` for scalars |
| `loop`, `while`, `for`      | `tyg_loop`/`tyg_endloop`, `break` depth from the loop stack |
| enum match                 | `tyg_branch_table` on the tag                  |
| call                        | `tyg_call`, aggregates by address, results in memory via `result` |
| inline function             | walked in place with the same environment as check, no call |
| `Array`, `Map`, `String`    | inline address arithmetic plus a bounds check and `tyg_trap` |
| `panic`                     | call `rt_panic`, then `tyg_unreachable`        |
| `extern`                    | `tyg_symbol(TYG_SYM_FOREIGN)`, same `tyg_call` |
| a global `let`             | `tyg_data` in `RODATA`, `DATA` or `BSS`, its bytes and relocations computed by gen |
| typed memory (C output)     | `tyg_at_field` on struct fields and on header ptr and len (one `{ptr, len}` record that Str and Slice are and Array and String start with), `tyg_at_type` on elements and derefs including `*#cast(...)`, `tyg_local_typed` for locals. Narrowed payloads, header stores and raw-storage initialization with `mem::write` use byte operations. |

Value layout: a struct is a `tyg_type_record` with natural offsets; an
enum is a record with a tag at 0 and the payload at the aligned offset,
built with overlapping fields; `?T` and `T | E` are enums;
`Str` is `{ptr, len}`; `Slice[T]` is `{ptr, len}` too; `Array[T]` is `{ptr, len, cap}`.

Debug info: `tyg_loc` on every statement, `tyg_debug_var` for every local,
`tyg_dt_*` for every type, built once per type next to `Type`.

## 10. Runtime

A small C file linked into every program, `rt.c`: the image reservation,
the reserved ranges behind arenas and heaps (`memory.h`: address space, page commits, the range list and the
Allocator calls that compiled containers make), checked containers (`memory_containers.h`), pointer-death records
(`memory_debug.h`), `rt_panic`
with file and line, printing, the unwinder, threads, and `memcpy`/`memset` wrappers.
On wasm the same file compiles with the image being the linear memory.

What std needs from the OS and the runtime does not is pomarlang, in OS files
(modules chapter, 1b): `std/os_unix.pmr` calls libc's `open`, `read`, `creat`,
`unlink` and `nanosleep`, `std/os_wasm.pmr` calls the host, and
`std/thread_unix.pmr` asks `sysconf` for the processor count, with the
constant from `thread_linux.pmr` or `thread_macos.pmr`. The runtime keeps the
clock, exit and the native arguments, which it uses itself or which only its
`main` sees. What is left under `#ifdef` in `rt.c` is what generated code
calls: memory, output, the unwinder, threads and channels.

The arena and the heap themselves are pomarlang too: `std/mem.pmr` and `std/heap.pmr`, with no compiler
support (no builtin types or functions, no conversions). Each reserved range starts with a `mem::Usage`
record, which `mem::print_usage` and `web::Frame(...)` read; an arena's and a heap's first field points at it, so
the runtime can name a full one.

### Threads

`std/thread` (spec chapter `threads.md`) uses OS threads with fixed stacks reserved during setup.
`spawn` is `#alloc`; its callback is a plain function pointer and receives caller-supplied allocator
handles in its argument. Programs link with `-lpthread`.

- **Check.** The callback's parameter and return type determine `Thread[R]`. Own checking requires every
  thread handle to be joined. Callback types exclude `#alloc`, so worker code cannot create arenas or heaps.
- **Gen.** Each callback type receives a generated entry thunk. Join returns its result without deep copying.
- **Runtime.** Channels hold fixed slots allocated from the supplied allocator. Send and receive copy bits;
  referenced buffers stay in their original arenas and heaps. Each allocator must be used by one thread at a time.
  Under wasm the worker executes synchronously.

### The call chain of a panic

With stack traces on (debug by default, `--stack-trace`; see the guide) a panic prints the
chain of calls. Native builds record nothing at run time; wasm keeps a shadow stack.

**Native.** gen emits no code for it. Every tinygen function starts `push rbp; mov rbp, rsp`
(arm64: an x29/x30 frame record), so `[fp]` is the caller's frame and `[fp+8]` a return address.

- **Table.** gen writes one read-only blob in worker 0, a record `symbol\0file\0name\0` per
  function with a body, and a generated `pmr_trace_info` gives it to the runtime when a chain is
  first printed. An executable's `main` raises the soft stack limit to 256 MB and installs the
  overflow handler; a shared library leaves the host's signals and stack alone. Without the table
  (`--no-stack-trace`) the runtime prints no chain.
- **Walk.** `rt_panic` starts at its own frame and follows the chain up to `main`'s frame,
  keeping the first 20 and the last 10 return addresses and counting the rest. Runtime frames
  come first and are skipped: only functions in the table are shown. The frame below `main` is
  `pmr_entry`, the last one found, and is dropped. `rt.c` is built with `-fno-omit-frame-pointer`
  so its own frames chain too.
- **Names and lines.** The runtime maps `/proc/self/exe` read-only (no arena memory), finds
  `.symtab` and `.debug_line`, and computes the load bias of a PIE from `main`'s address. A return
  address minus one lands inside the call instruction; its function symbol is looked up in the
  table, its row in the DWARF 2-4 line program (tinygen writes DWARF 4; the C paths ask the C
  compiler for `-gdwarf-4`). The innermost frame uses the panic's own file and line. A row in a
  different file than the function's own is code inlined from another module: it prints as
  `(inlined)`, then the function with the nearest earlier line of its own file. A cross-module
  inline expansion therefore starts with a row at the call's line and a store to a local's
  address, so tinygen emits an instruction under it.
- **Through C.** `--cc` and release builds go through the C compiler: `-g -gdwarf-4
  -fno-omit-frame-pointer -fno-optimize-sibling-calls`. tinygen's C carries one `#line` per
  statement and the lines after it would count up, so the driver repeats the directive on every C
  line first. `-O2` inlines small functions, and their frames are gone.
- **Overflow.** A SIGSEGV handler on a static alternate stack reads the registers from the
  context. A fault within 64 KB below the stack pointer is the stack running out: it builds the
  chain from the interrupted frame (a fault on the first instruction of a function uses the
  return address on top of the stack) and prints `stack overflow in f`; any other fault gets the
  default action. The depth is the 256 MB limit over the frame size, a few million small frames, so
  a runaway recursion touches that much memory before it stops.
- **macOS.** Names from `dladdr` and the same table, no lines, no overflow handler.
- **Windows.** A Win64 prologue saves rbp without leaving it pointing at the saved one, so there
  is no frame chain: the walk unwinds with `RtlVirtualUnwind` and the `.pdata` tables, which
  tinygen and the C compiler both write, and stops at `main` (`thr_main` in a thread). zig's linker
  writes no COFF symbol table, so the runtime maps the `.exe`, finds the DWARF sections from the
  section headers, and takes each function's symbol and range from its `DW_TAG_subprogram` in
  `.debug_info`; lines come from `.debug_line` as on Linux. Overflow is a vectored exception
  handler for `EXCEPTION_STACK_OVERFLOW`, with `SetThreadStackGuarantee` for its stack. The main
  thread's 256 MB stack is set at link time and the overflow is caught in its reserve; wine 10
  cannot deliver that, so there an overflow ends with exit code 1 and no chain. Arenas
  are reserved with `VirtualAlloc` and committed a megabyte at a time as the bump pointer passes.

**wasm.** There is no stack to walk, so gen (`gen_shadow`) wraps every function in a shadow
stack and the runtime keeps the chain.

- **Runtime.** `rt.c` has a fixed array of `{u32 fn, u32 line}` slots (65536) aligned to its own
  size, and one global, `rt_ss_top`, the address of the innermost slot. Slot 0 is a sentinel.
  `rt_panic` walks from `rt_ss_top` down and prints a line per frame after the panic's own first
  line; the innermost frame uses the panic's file and line, since its own line is not recorded. A
  long chain is elided in the middle.
- **Table.** One blob in worker 0: a `u32 {file, name}` offset pair per function (the function's id
  is its place in `fn_order`), then the NUL-terminated strings.
- **Entry.** Each function loads `rt_ss_top`, adds 8 to get its slot `me`, steps out to
  `rt_ss_overflow` if `me` has wrapped past the array (the low bits of the address are
  zero: no second load, no compare with a limit), stores `me` back and its id into the slot.
  `me` stays a tinygen value for the whole function.
- **Calls.** Before a call, the caller stores the line of the call into `me+4`: the callee
  never needs to know it. Arguments are evaluated first, so a call nested in an argument stores
  its own line before the outer one stores its.
- **Return.** Before every `ret`, `rt_ss_top = me - 8`. A panic never returns, so nothing needs
  unwinding.
- **Depth.** The host's stack is about 8 MB, enough for 65535 frames of up to about 120 bytes. A
  function with big locals can run out first: node's `RangeError: Maximum call stack size exceeded`.
- **Inline functions** expand into the caller's code and share its frame. One from another
  module also stores its call line first, so the chain can say where the foreign location sits.

Release builds without the switch emit none of this, and `rt.c` is compiled with
`PMR_RELEASE` and without `PMR_TRACE`, which leaves out the unwinder too.

## 11. Driver

```
<compiler> build main.src -o prog
```

A module record is one file. A module of several files (`sys.pmr`, `sys_linux.pmr`,
modules chapter 1b) loads its files for the target as consecutive records; each
points at the first with `unit`, and the collect pass files every declaration
under that first record. So the checker sees one module, while tokens, positions
and debug lines still say which file they come from. The driver probes the
module's possible file names with `open`, which is all it costs.

`pomar test` loads one more kind of file the same way: `x_test.pmr`, `x_unix_test.pmr` and
`x_<os>_test.pmr` follow the module's other files (`Module.is_test`), only in a test build, so a
normal build never looks for them. The modules named to `pomar test` read them (`Module.tests_run`),
and so does every project module they import, so a test file's `pub` helpers reach the tests of the
modules that import it whether one module runs or the whole project; std and vendor modules never
read theirs. The checker then collects the `test_` functions of the named modules' test files alone
(`test_decls`, with their signatures checked) and gen's `pmr_entry`
does not call `main`: for each test it asks `rt_test_want(id, len)` whether the binary's first
argument names it (or is `--list`, which prints the id) and calls the function if so. The driver
builds once, then runs the binary once per test, in its own process, with both output streams in
one temporary file, and prints the report.

Reads the root module, follows imports and runs the pipeline. Gen writes
one object per worker beside the output (`prog.0.o`, `prog.1.o`, ...); the
driver links them with the runtime through the system `cc` and removes
them. Every build compiles the whole program: nothing is kept between
builds but the objects of `#c_source` files (`~/.cache/pomar/c`).

## 12. Memory inside the compiler

Every array grows by doubling and is never freed before exit. Per-module
arrays are owned by the module record. There is no `free` call in the
compiler except in tests. A compile of a large program is a few dozen
large arrays, not millions of small objects.

## 13. Layout of the repository

```
src/            the compiler, C99: one .c file per pass, built as separate translation units
  common.h      basic types, growable arrays, memory, file names, the interner, tokens, modules, diagnostics
  ast.h         node kinds and flags, the parser's interface
  sema.h        types, declarations, signatures, builtin ids, the side tables the checker fills
  load.h        the loader's interface, the build constants
  os.h          a mutex, threads and directory listing, where POSIX and MSVC differ
  gen.h fmt.h apicmd.h pomarc.h   the interface of the file of the same name

  util.c        allocation, the interner, os.h's Windows half, file names and folder listings,
                diagnostics (error_at, Diag)
  lex.c         tokens, the newline rule
  parse.c       recursive descent, post-order nodes
  types.c       the type table: interning, flags, size and align
  check.c       collection of declarations, signatures, the single checking walk, ownership,
                stack origins, allocation effects, the functions the program reaches
  check/        check.c's source, in parts it includes in order: names, generics, decls, state,
                places, lint, calls, builtins, expr, stmt, program
  load.c        file loading: a module's files, imports, the prelude, #build values
  gen.c         tinygen emission
  gen/          gen.c's source, in parts: state, expr, stmt, builtins, program
  fmt.c         pomar fmt builds its layout from parser-recorded forms, source spans and tokens
  apicmd.c      pomar api: a module's pub declarations, signatures and doc comments, from the parse alone
  main.c        the driver: toolchain and targets, #c_source, pomar test, --watch, the command line, and
                the stages of a build that main runs in order
  pomarc.c      the front end as a library, for an editor (section 16); not part of the pomar binary

rt/             the runtime linked into every program
  rt.c          the one translation unit: platform layer, output, panics, containers, std/os, threads, entry
  memory.h memory_debug.h memory_containers.h memtrace.h
                parts of rt.c kept in files of their own and included at their place: not interfaces
  pow10.h g10.h generated tables for parsing and printing floats
  wasm/         the wasm32 host: core.mjs, host.mjs (node), web.mjs and libs.js (a page), the libc headers it lacks

std/            the standard library, in pomarlang; std/c holds the C that std/net, tls, process and tui link
vendor/         bindings for C libraries (SDL, raylib, GL, stb)
tools/
  pomarc/       pomarc.c bound for pomarlang programs
  lsp/          the language server, built on it
  gen_unicode.pmr   writes std/unicode.pmr's tables
test/
  ok/           programs that compile and run, with expected stdout
  err/          programs with the expected error lines
  fmt/          pomar fmt inputs (.input) and their formatted .pmr
  quick.sh      the fast suite, a few seconds: builds and runs quick.pmr
  quick.pmr     that suite as one program: the err and fmt checks through the front end in-process
                (tools/pomarc), the ok and project tests built with pomar on JOBS threads
  run.sh        the full suite, minutes: only at the very end of a task
  one.sh        one test, as run.sh runs them
examples/       the Goose sample ports and their expected output
bench/          the generated 50,000-line program and the JSON benchmark
doc/            guide.md, std.md, this file, and spec/, the design chapter by chapter
```

tinygen is not in the repository: the Makefile reads it from `TINYGEN` (a checkout of
github.com/bbodi/tinygen).

Where things are: `check.c` and `gen.c` are each one translation unit whose source is the files of
`check/` and `gen/`, included in order; the two files themselves hold only the list of parts and
what each has. `main.c` and `rt/rt.c` open with a list of their parts in file order. Inside every
file a part is a heading (`----`, under a boxed `====` in the bigger ones), so a part's name is
something to search for. A part is never compiled alone. The list of C files to compile is
written out in the Makefile (`SRC`, `LIBSRC`), `build.bat`, `tools/pomarc/pomarc.pmr`,
`test/lib_fuzz.sh` and `test/compiler_memory.sh`: a new file goes into each.

## 14. What is not here, on purpose

- No CFG, no SSA, no optimisation passes. tinygen does its local ones.
- No AST copies for inline functions, no separate "expanded" tree.
- No generic instantiation machinery for the builtins: they are code in
  `check.c` and `gen.c`, declared in std for documentation only.
- No incremental checking inside a module. The unit is the module.
- No region parameters on types. Allocator arguments identify the arena or heap an allocating call uses.
  Arena `free_all` and heap free remain the programmer's responsibility; debug pointer-death recording catches
  supported stale pointer stores at use, while stack-origin checking stays a compiler rule.

## 15. Status of the implementation

The first implementation follows this plan with these differences:

- All modules share one node array and one token array. Parsing and checking
  run on one thread; together they take about 25 ms for 50,000 lines.
- Code generation runs on worker threads. Before workers start, the compiler
  chooses the number of output files from program size (~3,000 nodes per
  native object, capped at 16; ~4,000 nodes per C shard, capped at
  `GEN_MAX_FILES`, or `-j n` when larger) and assigns functions largest-first
  to the lightest file, breaking ties by file index. Each file has its own
  tinygen module, and a worker writes one object (or one C file) at a time;
  file 0 also writes the statics, the printers, the key calls, the thread
  entries and the entry. Small programs use one worker. The C files compile
  in parallel. Linking uses mold or lld when one is on PATH. On Linux with
  GCC `--release`, `-j 1` selects single-partition LTO (`-flto-partition=one`)
  rather than parallel LTO (`-flto=auto` or `-flto=n`), so `--release -j 1`
  produces a different binary than a default parallel build while remaining
  deterministic for each `-j` value.
- The workers share three writes: the next file index under one lock, an
  `#embed` file read once under another, and, under `--time-trace`, a
  worker's own zone list, taken at its first zone under a third. A thread
  that cannot be joined may still record zones, so that build stops with
  `_Exit` and writes no trace. The string interner is filled before code
  generation; its id table is chunked and never moves, so the workers read
  it (`intern_find`) with no lock.
- Loops use tinygen blocks and jumps, not the structured calls, so `break`
  and `continue` across inline expansions are plain jumps.
- Inline functions are expanded by re-walking the callee's nodes with its
  declarations rebound; their storage is saved and restored around each
  expansion, so nested expansions of one function work.
- Indexing and loop overloading are rewrites the checker makes in place. For a
  user type, `x[i]` turns the index node into a deref of a new dot-call node
  `op::index(x, i)` (`op::index_mut(x, i)` when the place is being written: `set`,
  `&mut` and `for mut` set a flag while their place is typed), and
  `for a in x` replaces the loop's iterator with a call to `op::each(x)` or
  `op::each_mut(x)`. Everything after that, generic inference, argument modes,
  inline expansion, code generation, is the ordinary call path; gen has no
  case for either. The synthetic calls carry `C_USERIDX`, which selects the
  lookup that tries the type's own module first.
- Every builtin type and function has a declaration in `std/`, so it can carry documentation and a "jump to
  definition" works, but **nothing builtin is ever instantiated from source**: the compiler supplies the code,
  so compile time does not grow with the number of uses or of element types.
- `pub #builtin struct Name[T, ...]` (parser: an `N_STRUCT` with aux 1, no fields) is a type the compiler
  provides. Collect accepts it in `std/` only, for the names `Str`, `String` (the fixed type ids `TYPE_STR` and
  `TYPE_STRING`, kind `TY_STR` and `TY_STRING`), `Array`, `Slice` and `Map` (generic: `array_decl`,
  `slice_decl`, `map_decl`; `Slice` is declared in `std/array.pmr`). `instantiate_type` of a
  generic one returns the builtin `type_array(T)`, `type_slice(T)` or
  `type_map(K, V)` and no instance is made; `type_array` and `type_map` set the type's `decl` to the declaration, which is how dot-calls find the module. The layout
  (`type_layout`, `tgrecord`, `rt/rt.c`) is the compiler's. `Str`, `Array`, `Map` and `String` also get their private
  fields (`type_seed_fields`, `types_init`), so `a.len` from a user module says "len is private to module array".
- `#builtin fn name(...) -> R` (parser: an `N_FN` with aux 1 and body `NONE`) is a declaration whose code is the
  compiler's. Collect accepts it in any `std/*.pmr` and binds it to a builtin id from its name (`builtin_for`: the
  names of `bi_names`, the hidden ones `with_cap`, `with_len`, `ptr`, `from_ptr`), marks it
  `DF_BUILTIN` with the id in `aux2`, and never gives it a `Sig`, a body, a symbol or instances. `std/core.pmr` (the
  free functions, in the prelude), `std/array.pmr`, `std/map.pmr`, `std/str.pmr`, `std/string.pmr` (the prelude)
  and `std/mem.pmr` declare them. A call reaches the builtin one of two ways, and both end in
  `check_builtin`'s id and gen's `gen_builtin`:
  - a call by plain name (`len(a)`, `push(&mut a, mut allocator, x)`) or a dot-call on a type no std module declares goes to the
    builtin by name, as it always did; a dot-call on an `Array`, `Map`, `Str` or `String` finds the
    declaration in the type's module (`lookup_fn_for_dot`) and uses its id, so `len` on a Map is std/map.pmr's.
    The builtin's own checker (`check_builtin`) checks the arguments, with its own messages.
  - the builtins whose declaration carries a real signature (`bi_has_sig`, the table `bi_sig`: `ptr`, `from_ptr`,
    `as_bytes`, `byte_size`, the thread and channel ones, map `free`, `sort`, `sort_by`)
    are checked against it by `finish_builtin_sig_call`: the type parameters are bound from the written type
    arguments, a constructor's type, the arguments and the expected type (`infer_bound`, the first half of what
    infers an instance), the parameters are resolved under them (nothing is instantiated), and `check_args`
    checks the arguments with the modes, marks and messages of any call. The Sig it checks against is the
    call's own and never in `sigs`: a function first instantiated inside an argument puts its Sig there to
    stay. The call then goes to gen with its arguments in parameter order. So `sort`'s `a: []mut T` takes an
    Array, a Slice and a `[N]T` as any `[]mut T` parameter does, and gen reads the slice the conversion makes.
    A call by plain name, `sort(&mut xs)`, finds the declaration with `sig_builtin_decl`. What a signature
    cannot say is a rule run after it: `thread_rules`, and `sort_rules` (the elements have an order: a number,
    a Str or an `op::cmp`). What was resolved is kept (`bsigs`): per declaration the patterns inference matches
    (`sig_patterns`, which keeps them for every generic function: resolving them at each call was 40% of
    what a generic call cost over a plain one), and per list of type arguments the result type and the
    parameters, which stay on `sparams` with no Sig that owns them (`bsig_resolve`, found again by `bsig_kept`). They are kept only when
    they resolved without an error, so a bad one reports at each call. Such a call still costs about 1,100
    instructions more than a hand-written check: measure before moving a builtin called as often as `push` or
    `len`.
  - a #builtin fn is also callable through its module (`array::len(a)`), except the constructors
    and `slice`, which are called on a type or a value. `each`, `op::each_mut` and `consume` exist only as a for loop's source.
- `check/hooks.c` resolves open signatures after module collection and type resolution. It checks each
  implementation with placeholders, then indexes the declaration and nominal target with a separate
  entry per implementing module. Operator lowering keeps the hook identity on the synthetic call.
  A direct call selects an implementation from the first parameter or the explicit result key.
  The generated code calls the selected function with its ordinary signature.
- Functions of a module that share a name (`destroy` for `Ctx` and for `App`) are set up in `collect_module`. The
  first stays in the module table under the plain name; when a second arrives both get `Decl.shared` and a key
  `destroy@Type` (`fn_shared_type`). A lookup that finds a shared decl asks
  `shared_pick` for the one of the receiver's or first argument's type, so a name no other function shares costs
  one flag test. `App.destroy` as a value looks up the `@` key. The symbol ends in the decl index, `p_<mod>_destroy_<d>`.
- `fn Point.zero()` (`N_FN` with the type's token in `b`) is a declaration named `Point.zero` (`decl_node_name`):
  the module table holds it under that name, so a bare `zero`, `geom::zero` or a dot-call never finds it, and the
  symbol is `p_<mod>_Point__zero`. `check_type_fns` checks that the type is the module's own and the result makes
  it; `check_type_call` looks up `Type.name` for `Type.name(...)`; a builtin binds by the part after the dot.
- `...` and `#any` are types (`N_TY_ANY`) that only a `#builtin fn` declaration may use (the parser refuses them
  elsewhere): `values: ...` is any number of printable values, `#any` a type the builtin decides itself.
- A call of a builtin maps to its declaration for documentation and jump to definition: `builtin_decl_of_call`
  picks, among the declarations of the call's builtin id, the one whose first parameter is the type of the first
  argument, worked out on demand (`POMAR_DECL_MAP=1 pomar check f.pmr` prints every such pair). `POMAR_RESOLVE_DECLS=1`
  resolves every declared signature, so a typo in std shows (test/lint).
- `Slice[T]` (`TY_SLICE`, 16 bytes, flags `HOLDS_MEM | HAS_MUT`) is the view `{ptr, len}`. Its two fields are seeded public
  (`type_seed_fields`: `ptr: *mut T`, `len: int`), so `check_field` and `check_set` treat them like a struct's, and the
  `HAS_MUT` bit (its `ptr`) is what makes `check_launder` refuse a read-only source going into a `let mut`.
  `[]T` is parsed as `Slice[T]` and `[]mut T` as `Slice[T, mut]` (`parse_slice`: an empty `[]` where a type starts). Gen indexes, loops and
  measures it through the same header code as an Array, which reads `ptr` at 0 and `len` at 8. `a.slice(i, j)` is typed
  `Slice[T]` and marked `C_RO` unless its source is `&mut a` or `mut p`; `ro_view` makes `check_launder` see that mark on a
  call. An argument of a Slice parameter is checked as for a pointer to that Slice (`check_slice_arg` calls
  `check_ptr_arg`, so the marks and messages are one code path): an Array, `[N]T`, String or Str argument is converted
  (`slice_conv` sets the node's conversion, `conv_set`, to the pointer type, `unify` binds `T` through `slice_elem_of`). Gen makes the header
  through `gen_ptr_arg` (`gen_slice_arg`: the source's own header read-only, a fresh `{ptr, len}` temporary for a
  writable one and for a `[N]T`) and passes its two words by value (`gen_arg`). `clone` of a Slice is an
  `Array` (len = cap = len). A by-value `Array[T]` to `Slice[T]` is an ordinary `convertible` rule (the first two words).
- `Str` is declared in `std/str.pmr`, the prelude (with `std/array.pmr`, `std/map.pmr`, `std/string.pmr` and `std/core.pmr`), which the driver loads
  after the main module in every build (five small modules to parse, about 0.1 ms). Collect binds that struct decl to
  the fixed type id `TYPE_STR`; struct literals of a builtin type are errors outside the compiler, since the fields are
  private. The module is named `std_str` internally so symbols of a user's own `str` module do not collide.
  `from_bytes` and `from_cstr` are ordinary code over `Str.from_ptr`.
- Struct fields are private unless declared `pub`: `TField.priv`, set by `fill_fields` for the fields
  of a `struct` declaration only (variants, errors and anonymous structs are public). `check_field`
  and `check_constructor` compare the declaring module of the type (`types[t].decl`, which for a
  generic instance is the generic's module) with the module being checked. Everything else walks
  `tfields` without looking at it.
- wasm32 goes through tinygen's C output and clang. The runtime has a
  freestanding branch, and `rt/wasm/core.mjs` provides output, files, time
  and math: `rt/wasm/host.mjs` runs it under node, and `--target web` writes it with
  `rt/wasm/web.mjs` as the page's `pomar.js`, plus `index.html`, `libs.js` and the `--preload` files.
  A program's `#js_source` files go under `js/`, listed in a `libs.js` made after the runtime's (FFI chapter, 6a).
- `web::run` is pomarlang (`std/web.pmr`): natively and under node it loops itself, calling the frame and
  freeing the frame arena after each. In a browser `rt_web_detach` hands the page a step function, which
  `pmr_web_frame` calls on every animation frame.

## 16. The compiler as a library

`src/pomarc.c` makes the front end (lex, parse, check, fmt; no gen, no tinygen) a library for a language
server. `tools/pomarc/pomarc.pmr` binds it for pomarlang: its `#c_source` lines compile the C files
into the program that imports it. `make lib` builds `build/libpomarc.a` for C.

- **One session, the global tables.** `pc_load` resets every pass (`*_reset`: lengths to zero, memory
  kept, the interner kept) and loads again. The editor supplies separate scratch through
  `pc_set_syntax_memory` to reuse clean files across loads. Matching source reuses tokens. Matching
  token, number, node and extra-table bases also permit reuse of the parsed tree. Files with parse
  diagnostics, embedded inputs or build directives are parsed again. `pc_check` rebuilds semantics. There is no context struct: the hot
  paths keep their direct table reads. `pomarc::same_process_recheck_twice` checks a file, resets and checks it
  again in one process and compares the tables, which is how `test/same_process_recheck_twice.sh` proves the reset complete.
- **Errors are data.** With `diag_collect` set, `error_at` appends a `Diag` (file, byte offset, token
  length, message) instead of printing, and too many errors jump to `diag_bail` instead of exiting.
  `load_lenient` makes a missing module an error and an empty module.
- **Broken code checks.** The CLI stops after a syntax error; the library checks anyway, so an
  editor gets types while the text is half typed. `test/lib_fuzz.sh` cuts and damages every test,
  example and std file and checks each version without a crash.
- **Overlays.** `pc_overlay` gives a path the text of an unsaved buffer; `read_file` reads it first.
- **Queries.** After a check, a per-token index of nodes answers "what is at this offset";
  `node_ref`, `node_type`, the call a callee belongs to, and `builtin_decl_of_call` answer what it
  stands for. A generic body is checked per instance on the same tokens, so its names answer with
  the first instance's types. References compare the declaring token, so a generic's instances and a
  local seen again in an inline expansion count as one. The locals in scope at a place come from the
  tokens: a `let` lasts to the end of its block, a block's parameters to the end of the block, other
  bindings to the end of the first block after them. Doc comments are the `//` lines above a
  declaration.
- **Positions** are byte offsets; the language server turns them into lines and UTF-16 columns.

`tools/lsp` is that language server, one folder module. `server.pmr` turns one JSON-RPC message into
the messages to send back, with no I/O, so `test/ok/lsp_session.pmr` drives a session straight; `lsp.pmr`
frames them on stdin and stdout and runs each message in an arena of its own. The other files answer, a
topic each: `program.pmr` (which program a file is checked in, checking it, its diagnostics),
`positions.pmr` (byte offsets to the protocol's lines and characters, paths to URIs), `navigate.pmr`
(hover, definition, references, rename), `completion.pmr`, `signature.pmr`, `symbols.pmr` (document and
workspace symbols), `display.pmr` (semantic tokens, inlay hints, folding, formatting), `fixes.pmr` (quick
fixes) and `tests.pmr` (code lenses and test runs). The server applies a batch of edits to the overlay once.
A burst marks each affected project for checking. After a short pause, or before answering a request
that needs the program, the server checks each pending root and publishes its diagnostics. An edit
batch that leaves the text unchanged reuses the current result. The test runner services incoming
messages while a child process builds or runs a test.
`test/lsp.sh` keeps it up with the language: `test/lsp_sweep.pmr` asks about every name of every
test, example and std file, so a feature with a test in `test/ok` is covered without anyone adding it,
and only the causes `test/lsp_sweep.known` lists may go unanswered. A new one fails, and so does a line
there that no longer happens.
Diagnostics go to the open files only, and rename refuses std's names and modules. Workspace
symbol search keeps a per-file index under the workspace folders. A query compares the current
overlay or disk bytes with the indexed text. New and changed sources go through `pc_outline`,
which parses and collects their top-level names. Removed files drop out of the index. The checked
program stays available throughout the search.
Semantic tokens come from `pc_tokens`: each token of a file with what it is, from the declaration
it names (`tok_decl`, then the best node's `node_ref`), the field tables, or its kind; comments come
back from the gaps between tokens. A generic body no one instantiates was never checked, so its
names go by their looks. Edits arrive as ranges and are applied to the overlay's text.

A file is checked from its project's main file, found as `pomar build dir` finds it (`main.pmr`, or the
folder's one file with `fn main`) in the file's folder or the ones above, up to a `.git` or a workspace
folder, the topmost first, and kept when loading it reaches the file. So references and rename see a
module's users, and an edit to a module shows the errors it causes in the files that import it; a module
with a `pub fn main` that a bigger program calls is checked from that program. A file no main reaches is
its own root, and so are test files, but their imports are found from the project's folder, as `pomar
test dir` finds them (`pc_set_import_dir`): a test from the main that reaches its module, any other file
from the topmost main. Files for another OS and std's are their own roots.
