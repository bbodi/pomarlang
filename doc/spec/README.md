# Language spec

A systems language for a tinygen backend, native and wasm32. Design goals,
in order: compile speed, every mutation and resource hand-over visible at
the call site, no implicit anything.

| Chapter        | Covers                                                        |
|----------------|---------------------------------------------------------------|
| ownership.md   | own types, paths, the eight checker rules, containers of own values |
| mutation.md    | `let` / `let mut`, `set`, `*T` / `*mut T`, call-site marks, deep read-only, globals (`#unsafe let mut`) |
| enums.md      | named variants, root type always written, matching, narrowing |
| memory.md      | allocators, arenas and heaps, temporary memory, fixed-capacity containers |
| errors.md      | `error` declarations and sets, widening, `T \| E`, `Nothing \| E`, `orelse` |
| functions.md   | declarations, named args, dot-call sugar, operators and declared hooks, `*fn` pointers, numbers |
| modules.md     | file = module, `::`, `pub`, dot-call lookup, parallel compile |
| strings.md     | `Str`, `String`, `c'a'`, equality and bytewise ordering                     |
| structs.md     | every field named, no defaults, no embedding, no tuples, `[N]T` fixed arrays |
| blocks.md      | `#block` inline functions, `for` sugar, control flow in blocks |
| grammar.md     | tokens, newline rule, the whole grammar, why it is context free |
| generics.md    | `[T]` on functions, structs, enums; inference; per-instance checking |
| ffi.md         | `extern`, `#unsafe`, the full list of unchecked operations    |
| threads.md     | `std/thread`: spawn and join, a thread's arena, channels that carry copies, atomics |

## Decisions in one place

- Types: numeric types lowercase (`int`, `u8`, `f64`), everything else
  CamelCase (`Str`, `String`, `bool` is the exception, `Nothing`, `Never`).
- Marks: `set` on writes, `&mut x` / `mut p` / `own x` at call sites,
  `let mut` on writable bindings, `own` on every own declaration, `#` on
  every compile-time or unchecked thing.
- Generics with `[T]`, inferred at each use, checked per instance (generics.md).
  `Array[T]`, `Map[K, V]`, `?T`, `T | E` are builtin, and so are `Thread[R]` and `Channel[T]`, in `std/thread`; every builtin is declared in `std/`.
- No overloading, except by the first parameter's type: a module's functions share a
  name when that type differs (functions.md, 1). `x[i]` and `for x in v` on a user type call the
  functions `op::index`, `op::index_mut`, `op::each`, `op::each_mut` (functions.md, 3a), and the
  operators, which call `op::add`, `op::eq`, `op::cmp` and the rest (functions.md, 3c).
  No methods, no closures, precedence only for the tiers every language agrees on
  (grammar.md, 6). No implicit
  conversions except: own-type variant to its enum, error to its superset,
  lossless numeric widening, `T` to `?T`, `T` or `E` to `T | E`, `T | E` to `T | F` for an `F`
  that holds `E` (errors.md, 3), and a
  function's name to its `*fn` type (functions.md, 9).
- Every semantic event has a token you can grep for. `set` finds the writes,
  `#unsafe set` and `#unsafe &mut` the writes to a global, `own` the hand-overs,
  `&mut` the mutable borrows, `op::add` the operator, and
  `fn name` the definitions, one per first parameter type, because there are no methods
  (`x.f(y)` is `f(x, y)`). A new feature must
  keep this true: nothing that changes state, ownership or which function runs
  without a token at the place where it happens.

## Deferred

- Code point literal and type.
