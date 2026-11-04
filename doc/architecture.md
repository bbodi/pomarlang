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
| write       | module     | tinygen module              | object file                     |

Lex, parse, collect, check, and gen touch one module and never another
module's mutable state, so each can run per module on a thread. The
signatures pass is sequential in import order and is small. Version one
is single-threaded with the same structure.

## 2. Core ids

```c
typedef uint32_t TokId, NodeId, TypeId, StrId, DeclId, ModId;
#define NONE UINT32_MAX
```

Every reference between tables is one of these. Equality of names and of
types is an integer compare.

## 3. Strings

One global interner. `StrId` is an index into `str_off[]`/`str_len[]`;
bytes live in one growing buffer. The interner is the only hash table in
the compiler, and it is filled by the lexer, so later passes compare ids.

## 4. Tokens

```c
typedef struct { uint8_t kind; uint32_t off; } Tok;   /* 8 bytes */
```

`off` is a byte offset into the module's source. Length is recomputed when
needed (identifiers and literals are re-lexed on demand, which is rare:
error messages and literal values). Identifiers carry their `StrId` in a
parallel array `tok_str[]`, filled by the lexer. Line and column come from
a binary search in `line_start[]`, only when printing an error.

The newline rule lives in the lexer: it emits `TOK_NL` unless the previous
token is in the continuation set (grammar chapter).

## 5. Nodes

```c
typedef struct {
    uint8_t  kind;      /* NodeKind */
    uint8_t  flags;     /* own / mut / &mut marks, let mut, pub, ... */
    uint16_t aux;       /* small payload: binop, numeric type, arg count */
    TokId    tok;       /* for errors and for the identifier's StrId */
    uint32_t a, b;      /* meaning per kind: child NodeId, or extra range */
} Node;                 /* 16 bytes */
```

Per module: `Node nodes[]`, `uint32_t extra[]`. A node with a fixed shape
puts its children in `a` and `b`. A node with a list (call args, block
statements, struct fields, match arms) stores `a = start, b = end` into
`extra[]`, which holds `NodeId`s.

**Post-order.** The parser appends a node after its children, so the
subtree of node `n` is the contiguous range `[first_child(n), n]`. Walking
a subtree is a loop over a range. The root of a function body is the last
node of that function.

Types in source (`*mut Array(int)`) are nodes too, kind `N_TYPE_*`,
resolved to a `TypeId` by the signatures or check pass and stored in
`node_type[]`.

## 6. Declarations

```c
typedef struct {
    uint8_t  kind;      /* fn, struct, enum, error, error set, static, extern, param, local */
    uint8_t  flags;     /* pub, own, mut, inline (has #block) */
    StrId    name;
    ModId    mod;
    NodeId   node;
    TypeId   type;      /* fn signature type, struct type, static's type */
} Decl;
```

Per module: `Decl decls[]` and a sorted `(StrId, DeclId)` array for lookup
by name, built once by collect. Lookup is a binary search; modules are
small. Locals and parameters are decls too, appended during check and
discarded after the function.

## 7. Types

```c
typedef struct {
    uint8_t  kind;      /* int kinds, bool, Str, ptr, array, map, opt, result, struct, enum, error set, fn, block, nothing, never */
    uint8_t  flags;     /* OWN, HOLDS_MEM, HAS_MUT_PTR, PACKED */
    uint16_t count;     /* fields, variants, params */
    uint32_t size, align;
    TypeId   a, b;      /* pointee, element, key/value, ok/err, return */
    uint32_t extra;     /* fields/variants/params in type_extra[] */
    DeclId   decl;      /* for nominal types */
} Type;
```

One global `Type types[]`. Structural types (`*mut T`, `Array(T)`, `?T`,
`Result(T, E)`, `#block(...)`) are interned through a small hash on
`(kind, a, b)`, so each exists once and `TypeId` equality is type
equality. Nominal types are created by their declaration.

The three flags the spec leans on, `OWN`, `HOLDS_MEM`, `HAS_MUT_PTR`, are
computed when the type is created, from its parts. Size and alignment are
computed then too, after all field types are known; the signatures pass
orders struct declarations by dependency within a module.

Error tags are numbered globally in the signatures pass. An error set type
keeps its members as a sorted `TypeId` list in `type_extra[]`; widening
is a subset check on two sorted lists.

## 8. Check

One recursive walk per function body. For each node it computes and
stores:

| Table              | Per   | Holds                                  |
|--------------------|-------|----------------------------------------|
| `node_type[]`      | node  | `TypeId` of the expression or place    |
| `node_ref[]`       | node  | `DeclId` an identifier resolved to     |
| `node_flags[]`     | node  | READONLY, IS_PLACE, CONSUMES, NEEDS_WIDEN |

And carries on the stack, not in tables:

- **Scope**: a stack of `(StrId, DeclId)` for locals, searched backwards.
  The arena depth of each local sits in its `Decl`.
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

Errors are appended to one array `(ModId, TokId, message)` and printed
sorted at the end. The messages are the ones in the spec tables, exact.

## 9. Gen

One walk per function, emitting tinygen calls as it goes. There is no
other IR.

| Language                    | tinygen                                        |
|-----------------------------|------------------------------------------------|
| local, parameter            | `tyg_local_typed`, `tyg_param`                 |
| place                       | `tyg_addr` through `tyg_at_local/val/sym`, `tyg_at_field`, `tyg_at_elem` |
| read of a scalar            | `tyg_load`; aggregate reads stay addresses     |
| `set`                       | `tyg_store` or `tyg_copy`                      |
| `if`, `if … then`           | `tyg_if`/`tyg_else`/`tyg_endif`, `tyg_select` for scalars |
| `loop`, `while`, `for`      | `tyg_loop`/`tyg_endloop`, `break` depth from the loop stack |
| enum match                 | `tyg_switch_begin` on the tag                  |
| call                        | `tyg_call`, aggregates by address, results in memory via `result` |
| inline function             | walked in place with the same environment as check, no call |
| `arena { }`                 | `rt_arena_mark` / `rt_arena_reset` calls around the block |
| `Array`, `Map`, `String`    | inline address arithmetic plus a bounds check and `tyg_trap` |
| `panic`                     | call `rt_panic`, then `tyg_unreachable`        |
| `extern`                    | `tyg_symbol(TYG_SYM_FOREIGN)`, same `tyg_call` |
| a global `let`             | `tyg_data` in `DATA` or `BSS`, initialised by a generated `mod_init` proc |

Value layout: a struct is a `tyg_type_record` with natural offsets; a
enum is a record with a tag at 0 and the payload at the aligned offset,
built with overlapping fields; `?T` and `Result(T, E)` are enums;
`Str` is `{ptr, len}`; `Slice(T)` is `{ptr, len}` too; `Array(T)` is `{ptr, len, cap}`.

Debug info: `tyg_loc` on every statement, `tyg_debug_var` for every local,
`tyg_dt_*` for every type, built once per type next to `Type`.

## 10. Runtime

A small C file linked into every program, `rt.c`: the image reservation,
the arena stack, `rt_alloc`, `rt_arena_mark`, `rt_arena_reset`, `rt_panic`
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

### Threads

`std/thread` (spec chapter `threads.md`). The native image is 64 slots of arena regions, one per
running thread, and the arena stack, the output buffer and the unwinder's stop frame are
thread-local. Programs link with `-lpthread`.

- **Check.** `spawn`'s first argument is any value of a `*fn` type with one parameter, and its
  second is checked by `check_fnptr_arg` as the argument of a call through it. The type goes into
  `spawn_types`. `Thread(R)` is own and holds memory, and `type_has_ptr` counts it,
  so the escape rule, the stack taint and the ownership rules keep it inside its arena and
  function. The other functions of `std/thread` carry real signatures (`bi_has_sig`);
  `thread_rules` adds what a signature cannot say about channels.
- **Gen.** Each `*fn` type in `spawn_types` gets a thread entry, `gen_thunk`, written by worker 0
  and foreign in the others. `spawn` allocates the record and calls `rt_spawn`; `join` loads the result from the
  address `rt_join` returns. Values that cross between threads use relocation tables, `clone`'s
  tables with a node for raw pointers (`reloc_table`).
- **Runtime.** `rt_spawn`, `rt_join`, `rt_chan_*` and the relocation (`dc_fix` under a `DcCtx`).
  Under wasm `rt_spawn` runs the thread at once in an arena block.

### The call chain of a panic

With stack traces on (debug by default, `--stack-trace`; see the guide) a panic prints the
chain of calls. Native builds record nothing at run time; wasm keeps a shadow stack.

**Native.** gen emits no code for it. Every tinygen function starts `push rbp; mov rbp, rsp`
(arm64: an x29/x30 frame record), so `[fp]` is the caller's frame and `[fp+8]` a return address.

- **Table.** gen writes one read-only blob in worker 0, a record `symbol\0file\0name\0` per
  function with a body, and `pmr_entry` hands it to `rt_trace_init` before anything else runs.
  The call also raises the soft stack limit to 256 MB and installs the overflow handler. Without
  the call (`--no-stack-trace`) the runtime prints no chain.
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
  default action.
- **macOS.** Names from `dladdr` and the same table, no lines, no overflow handler.
- **Windows.** A Win64 prologue saves rbp without leaving it pointing at the saved one, so there
  is no frame chain: the walk unwinds with `RtlVirtualUnwind` and the `.pdata` tables, which
  tinygen and the C compiler both write, and stops at `main` (`thr_main` in a thread). zig's linker
  writes no COFF symbol table, so the runtime maps the `.exe`, finds the DWARF sections from the
  section headers, and takes each function's symbol and range from its `DW_TAG_subprogram` in
  `.debug_info`; lines come from `.debug_line` as on Linux. Overflow is a vectored exception
  handler for `EXCEPTION_STACK_OVERFLOW`, with `SetThreadStackGuarantee` for its stack. Arenas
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
`x_<os>_test.pmr` follow the module's other files (`Module.is_test`), only for the modules under
test and only in a test build, so a normal build never looks for them. The checker then collects the
`test_` functions of those files (`test_decls`, with their signatures checked) and gen's `pmr_entry`
does not call `main`: for each test it asks `rt_test_want(id, len)` whether the binary's first
argument names it (or is `--list`, which prints the id) and calls the function if so. The driver
builds once, then runs the binary once per test, in its own process, with both output streams in
one temporary file, and prints the report.

Reads the root module, follows imports, runs the pipeline, writes one
object per module into a cache directory named by a hash of the source,
and links with the system `cc` for now. Unchanged modules are not
recompiled: the signatures of its imports and its own source hash decide.

## 12. Memory inside the compiler

Every array grows by doubling and is never freed before exit. Per-module
arrays are owned by the module record. There is no `free` call in the
compiler except in tests. A compile of a large program is a few dozen
large arrays, not millions of small objects.

## 13. Layout of the repository

```
src/
  main.c        driver, link step
  load.c        file loading: a module's files, imports, the prelude, #build values
  api.c         the front end as a library, for an editor (section 16)
  str.c         interner
  lex.c         tokens, newline rule
  parse.c       recursive descent, post-order nodes
  collect.c     decl tables per module
  types.c       type table, flags, size and align, interning
  check.c       the single checking walk, ownership, arena depth
  gen.c         tinygen emission
  apicmd.c      pomar api: a module's pub declarations, signatures and doc comments, from the parse alone
  fmt.c         pomar fmt: a second descent over the tokens into a pretty-printer document
  diag.c        error list, line lookup, printing
  rt/rt.c       runtime linked into programs
test/
  ok/           programs that compile and run, with expected stdout
  err/          programs with the expected error lines
  fmt/          pomar fmt inputs (.input) and their formatted .pmr
  quick.sh      the fast suite, a few seconds: builds and runs quick.pmr
  quick.pmr     that suite as one program: the err and fmt checks through the front end in-process
                (tools/pomarc), the ok and project tests built with pomar on JOBS threads
  run.sh        the full suite, minutes: only at the very end of a task
  one.sh        one test, as run.sh runs them
third_party/tinygen/   as a git submodule
```

## 14. What is not here, on purpose

- No CFG, no SSA, no optimisation passes. tinygen does its local ones.
- No AST copies for inline functions, no separate "expanded" tree.
- No generic instantiation machinery for the builtins: they are code in
  `check.c` and `gen.c`, declared in std for documentation only.
- No incremental checking inside a module. The unit is the module.
- No arena parameters on types (`players: in(world) Array(Player)` with a
  named `arena world { }`). Considered when stores into containers that came
  from a call needed a redirect that changed nothing. It is a region type
  system: every struct holding such a field, and every function touching it,
  needs the parameter, and it still needs the pointer propagation. The origin
  check (memory chapter, 3a) covers the cases that motivated it, with `in(...)`
  for the rest.

## 15. Status of the implementation

The first implementation follows this plan with these differences:

- All modules share one node array and one token array. Parsing and checking
  run on one thread; together they take about 25 ms for 50,000 lines.
- Code generation runs on worker threads. The functions are dealt out by
  size, largest first, to the least loaded worker; each worker owns a
  tinygen module and writes one object (or one C file), and worker 0 also
  writes the statics and the entry. Small programs use one worker. The C
  paths split much finer, since a C compile is about 50 times slower than
  tinygen, and the C files compile in parallel. Linking uses mold or lld
  when one is on PATH.
- The string interner is the only shared structure the workers write; it
  takes a lock, and its id table is chunked so reads need none.
- Loops use tinygen blocks and jumps, not the structured calls, so `break`
  and `continue` across inline expansions are plain jumps.
- Inline functions are expanded by re-walking the callee's nodes with its
  declarations rebound; their storage is saved and restored around each
  expansion, so nested expansions of one function work.
- Indexing and loop overloading are rewrites the checker makes in place. For a
  user type, `x[i]` turns the index node into a deref of a new dot-call node
  `x.index(i)` (`x.index_mut(i)` when the place is being written: `set`,
  `&mut` and `for mut` set a flag while their place is typed), and
  `for a in x` replaces the loop's iterator with the dot-call `x.each()` or
  `x.each_mut()`. Everything after that, generic inference, argument modes,
  inline expansion, code generation, is the ordinary call path; gen has no
  case for either. The synthetic calls carry `C_USERIDX`, which selects the
  lookup that tries the type's own module first.
- Every builtin type and function has a declaration in `std/`, so it can carry documentation and a "jump to
  definition" works, but **nothing builtin is ever instantiated from source**: the compiler supplies the code,
  so compile time does not grow with the number of uses or of element types.
- `pub #builtin struct Name[T, ...]` (parser: an `N_STRUCT` with aux 1, no fields) is a type the compiler
  provides. Collect accepts it in `std/` only, for the names `Str`, `String` (the fixed type ids `T_STR_ID` and
  `T_STRING_ID`, kind `TY_STR` and `TY_STRING`), `Array`, `Slice`, `Map`, `Pool` and `Handle` (generic: `array_decl`,
  `slice_decl`, `map_decl`, `pool_decl`, `handle_decl`; `Slice` is declared in `std/array.pmr`). `instantiate_type` of a
  generic one returns the builtin `type_array(T)`, `type_slice(T)`,
  `type_map(K, V)`, `type_pool(T)` or `type_handle(T)` and no instance is made; `type_array`, `type_map`, `type_pool`
  and `type_handle` set the type's `decl` to the declaration, which is how dot-calls find the module. The layout
  (`type_layout`, `tgrecord`, `rt/rt.c`) is the compiler's. `Str`, `Array`, `Map` and `String` also get their private
  fields (`type_seed_fields`, `types_init`), so `a.len` from a user module says "len is private to module array".
  A `Pool(T)` is 56 bytes (`RtPool`: elements, generations, free list, len, cap, top, nfree) and a `Handle(T)` one
  64-bit word, the generation over the slot index.
- `#builtin fn name(...) -> R` (parser: an `N_FN` with aux 1 and body `NONE`) is a declaration whose code is the
  compiler's. Collect accepts it in any `std/*.pmr` and binds it to a builtin id from its name (`builtin_for`: the
  names of `bi_names`, the hidden ones `with_cap`, `with_len`, `ptr`, `from_ptr`, and the pool's by module), marks it
  `DF_BUILTIN` with the id in `aux2`, and never gives it a `Sig`, a body, a symbol or instances. `std/core.pmr` (the
  free functions, in the prelude), `std/array.pmr`, `std/map.pmr`, `std/str.pmr`, `std/string.pmr` (the prelude),
  `std/pool.pmr` and `std/mem.pmr` declare them. A call reaches the builtin one of two ways, and both end in
  `check_builtin`'s id and gen's `gen_builtin`:
  - a call by plain name (`len(a)`, `push(&mut a, x)`) or a dot-call on a type no std module declares goes to the
    builtin by name, as it always did; a dot-call on an `Array`, `Map`, `Str`, `String`, `Pool` or `Handle` finds the
    declaration in the type's module (`lookup_fn_for_dot`) and uses its id, so `len` on a Map is std/map.pmr's.
    The builtin's own checker (`check_builtin`) checks the arguments, with its own messages.
  - the builtins whose declaration carries a real signature (`bi_has_sig`: `ptr`, `from_ptr`, every Pool function)
    are checked against it by `finish_builtin_sig_call`: the type parameters are bound from the written type
    arguments, a constructor's type, the arguments and the expected type (`infer_bound`, the first half of what
    infers an instance), the parameters are resolved under them into a Sig that lives for this call only
    (nothing is instantiated), and `check_args` checks the arguments with the modes, marks and messages of any
    call. The call then goes to gen with its arguments in parameter order.
  - a #builtin fn is also callable through its module (`pool::insert(...)`, `array::len(a)`), except the constructors
    and `slice`, which are called on a type or a value. `each`, `each_mut` and `consume` exist only as a for loop's source.
- `...` and `#any` are types (`N_TY_ANY`) that only a `#builtin fn` declaration may use (the parser refuses them
  elsewhere): `values: ...` is any number of printable values, `#any` a type the builtin decides itself (the result of `ok` and `err`).
- A call of a builtin maps to its declaration for documentation and jump to definition: `builtin_decl_of_call`
  picks, among the declarations of the call's builtin id, the one whose first parameter is the type of the first
  argument, worked out on demand (`POMAR_DECL_MAP=1 pomar check f.pmr` prints every such pair). `POMAR_RESOLVE_DECLS=1`
  resolves every declared signature, so a typo in std shows (test/lint).
- `Slice(T)` (`TY_SLICE`, 16 bytes, flags `HOLDS_MEM | HAS_MUT`) is the view `{ptr, len}`. Its two fields are seeded public
  (`type_seed_fields`: `ptr: *mut T`, `len: int`), so `check_field` and `check_set` treat them like a struct's, and the
  `HAS_MUT` bit (its `ptr`) is what makes `check_launder` refuse a read-only source going into a `let mut`.
  `*[T]` is parsed as `*Slice(T)` (`parse_type_one`: a `[` after `*` that does not hold a count). Gen indexes, loops and
  measures it through the same header code as an Array, which reads `ptr` at 0 and `len` at 8. `a.slice(i, j)` is typed
  `Slice(T)` and marked `C_RO` unless its source is `&mut a` or `mut p`; `ro_view` makes `check_launder` see that mark on a
  call. At a call, `check_ptr_arg` converts an Array, `[N]T`, String or Str argument to `*Slice(T)` (`slice_conv` sets
  `node_conv` to the parameter's type, `unify` binds `T` through `slice_elem_of`), and `gen_ptr_arg` builds the header
  (`gen_slice_arg`): the source's own header for a read-only `*Slice`, a fresh `{ptr, len}` temporary for `*mut Slice`
  and for a `[N]T`. `slice_of_stack` carries the stack-view taint through such an argument. `clone` of a Slice is an
  `Array` (len = cap = len). A by-value `Array(T)` to `Slice(T)` is an ordinary `convertible` rule (the first two words).
- `Pool` is the builtin of `std/pool.pmr`: `p[h]` is the user-type index rewrite (`*index(p, h)`) whose `index` is
  a builtin returning the slot's address after the generation check; `for h, s in p` and `pool::free(own p)` are
  loop kinds of their own (`FK_POOL`, `FK_POOL_PTR`, `FK_POOL_FREE`), which visit the live slots in slot order.
  `clone` of a pool is a deep copy (`DC_POOL`, `rt_deep_copy`): the three tables are copied, then the live
  elements. Inserting checks the arena depth in debug builds like `push` does.
- `Str` is declared in `std/str.pmr`, the prelude (with `std/array.pmr`, `std/map.pmr`, `std/string.pmr` and `std/core.pmr`), which the driver loads
  after the main module in every build (five small modules to parse, about 0.1 ms). Collect binds that struct decl to
  the fixed type id `T_STR_ID`; struct literals of a builtin type are errors outside the compiler, since the fields are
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
- `web::run(frame)` is the one `#builtin` of `std/web.pmr` (`BI_WEB_RUN`). It carries a real signature,
  `run(frame: *fn(f64) -> bool)`, checked like `join`'s, and gen passes the pointer's value to
  `rt_web_run`. Programs that do not import `std/web` never reach it.

## 16. The compiler as a library

`src/api.c` makes the front end (lex, parse, check, fmt; no gen, no tinygen) a library for a language
server. `tools/pomarc/pomarc.pmr` binds it for pomarlang: its `#c_source` lines compile the C files
into the program that imports it. `make lib` builds `build/libpomarc.a` for C.

- **One session, the global tables.** `pc_load` resets every pass (`*_reset`: lengths to zero, memory
  kept, the interner kept) and loads again; `pc_check` checks. There is no context struct: the hot
  paths keep their direct table reads. `POMAR_CHECK_TWICE=1 pomar check` runs the front end twice in
  one process and compares the tables, which is how `test/check_twice.sh` proves the reset complete.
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

`tools/lsp` is that language server. `server.pmr` turns one JSON-RPC message into the messages to
send back, with no I/O, so `test/ok/lsp_session.pmr` drives a session straight; `lsp.pmr` frames
them on stdin and stdout and runs each message in an arena of its own. A change overlays the buffer
and re-checks the whole program rooted at the changed file; the check waits while more input is
already buffered, so a burst of keystrokes checks once: about 20 ms for the 50k-line benchmark
with `--release`.
Diagnostics go to the open files only, and rename refuses std's names and modules. Workspace
symbols look past the program: every `.pmr` file under the workspace folders goes through
`pc_outline`, which lexes and parses a text on the side, keeps its top-level names, and takes the
tokens, nodes and diagnostics back off, as `pc_fmt` does, so the loaded program stays as it was.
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
