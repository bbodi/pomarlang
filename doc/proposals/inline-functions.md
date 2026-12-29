# Proposal: `#inline` Function Annotation

- **Status:** Rejected for now
- **Date:** 2026-12-28

## Summary

Add an `#inline` prefix annotation for functions (including `#impl(...)` hooks) that expands the callee's body directly at every call site during code generation — for both the C backend (`--emit-c` / `--release`) and native `tinygen` — using the compiler's existing IR-level inlining machinery.

## Motivation

This came up while implementing `UncheckedSlice[T, m]` (`std/array.pmr`). Implementing indexing via `#impl(op::index)` lowers `view[i]` to a normal function call (`p_std_array_at_...(&view, i)`):

- In native `tinygen` (debug builds), every `view[i]` emits a real `CALL` instruction.
- In `--release`, inlining relies on `cc -O2` and LTO. However, `src/gen/program.c` splits generated C across multiple files (`out.0.c .. out.N.c`), and LTO is disabled on **Wasm, MSVC, `--archive`, and `--release --stack-trace`** (`src/main.c`). On those targets, small cross-file functions (`op::index`, `Vec3` arithmetic, `BitSet.has`, grid/arena accessors) cannot be inlined by the C compiler at all.

The immediate workaround for `UncheckedSlice` was direct compiler lowering in `N_INDEX` (`src/check/places.c` and `src/gen/state.c`). The question was whether `#inline` would eliminate that class of compiler special cases by letting `op::index` (and similar small helpers/operators) simply be `#inline` functions.

## Feasibility Assessment

**Technically very feasible.** Most of the machinery already exists for `#block` and `#text` functions:

- **Single IR for both backends:** Both `--emit-c` / `--release` and native `tinygen` emit from `src/gen.c` into tinygen IR (`tyg_*`).
- **Existing call-site expansion:** `gen_inline()` (`src/gen/expr.c`) already expands a function body directly into the caller's `tyg_proc` (binding parameters in `dstore`, lowering `return` in `src/gen/stmt.c` to store into `fr.result` and jump to `fr.exit`, and restoring `dstore` on exit). Both C and native backends automatically get the inlined body.
- **Existing guards:** Recursion cycles across inline functions are already caught by Tarjan SCC in `check_inline_cycles()` (`src/check/program.c`), and code-bloat warnings already exist in `warn_pastes()` (`src/check/program.c`).
- **AST & parser headroom:** `Node.flags` (`u8` in `src/ast.h`) still has free bits on `N_FN`, and `src/parse.c` already handles prefix directives (`#unsafe`, `#alloc`, `#export`, `#impl(...)`).
- **Zero-cost `UncheckedSlice` indexing works with existing folds:** `if build::DEBUG` already constant-folds via `C_IF_ELSE` in `gen_if()` (`src/gen/expr.c`), and `mem::at` lowers directly to `tyg_ptr_add` (`src/gen/builtins.c`).

## Required Compiler Work & Gaps

Implementing `#inline` cleanly is not just flipping `DF_INLINE`; two groups of real issues would need to be addressed:

### 1. Decoupling `DF_INLINE` from `#block` / `#text`

Today `DF_INLINE` is overloaded to mean both *"expanded at call site"* and *"takes a `#block` or `#text` parameter"*:

- **`for` loops (`src/check/stmt.c`):** `iter_is_special()`, `iterated_place()`, and `check_for()` treat every `DF_INLINE` function as a `#block` iterator. An `#inline fn` returning a `Slice` or `Array` would fail in `for x in make_view()` unless `for` specifically checks for a trailing `TY_BLOCK` parameter.
- **Paste warnings (`src/check/program.c`):** `warn_pastes()` assumes an inline function's last parameter is `#block` or `#text`.
- **Hook modifiers (`src/parse.c`):** `#impl(...)` currently rejects prefix modifiers; `#inline` would need to be allowed on `#impl` while forbidden on `#decl`, `#export`, `#extern`, `#builtin`, and `main`.
- **Addressability & runtime-dispatched hooks:** Today `DF_INLINE` functions emit no standalone symbol (`fn_order` in `src/check/program.c`), so `*fn` (`src/check/places.c`), `sort` (`op::cmp` in `src/check/builtins.c`), `Map` (`op::eq` / `op::hash` in `src/check/builtins.c`), and `?T == ?T` (`src/check/expr.c`) all reject `DF_INLINE`. A design would have to choose between keeping `#inline` non-addressable (simplest) or emitting a standalone symbol on demand when referenced by address/hook.
- **Const evaluation (`src/check/program.c`):** `const_fn_call()` and `const_call()` currently reject `DF_INLINE` / `C_INLINE` and would need to permit plain `#inline` functions.
- **Tooling & docs:** `src/fmt.c`, `src/apicmd.c`, `src/pomarc.c` (LSP), and language/directive documentation.

### 2. Hot-Loop Codegen Regressions in `gen_inline()`

As written today, `gen_inline()` (`src/gen/expr.c`) was designed for outer `#block` loops, not inner-loop per-element accessors:

1. **Wipes caller bounds proofs:** `gen_inline()` unconditionally calls `forget_range_facts()` at entry. Calling an `#inline` `view[i]` inside `for i in 0..arr.len()` would destroy the `rfacts` bounds proof for `arr[i]` in the same loop. Statements inside the inlined body should trigger normal `range_store_barrier()` calls instead.
2. **Revokes C aliasing metadata:** Pointer arguments go through `gen_ptr_arg()` rather than `gen_call_ptr_arg()`, calling `addr_of()` (`src/gen/state.c`) and revoking `TYG_LOCAL_IMMUTABLE` on the caller's local; `src/gen/effects.c` also drops `param_deref_only` across `C_INLINE`.
3. **Debug-mode `anchor_call()` overhead:** For cross-module inlines when `gen_trace` is enabled, `anchor_call()` creates a 1-byte address-taken stack local and emits a store on every call. Fine for an outer `for` loop, expensive for per-element `view[i]` in debug builds.
4. **Return-slot overhead in `tinygen`:** `gen_inline()` always allocates a `temp(rt)` local (`fr.result`), stores into it on `return`, jumps to `fr.exit`, and loads it back. `cc -O2` eliminates this completely in `--release`, while `tinygen` retains small stack-slot/branch overhead unless given a fast path for trivial single-return bodies.

## What `#inline` Does and Does Not Replace

- **Does replace:** Codegen-only special cases for thin wrappers and operator hooks (`op::index`, `op::add`/`mul`, vector math, bitset/grid accessors) across both C and `tinygen`.
- **Does not replace:**
  - **Checker-level borrow / stack-escape tracking:** Checking is intraprocedural and does not expand inline bodies, so `src/check/places.c` would still need its `UncheckedSlice` borrow rule (absent a general lifetime/borrow annotation system).
  - **Direct caller `file:line` on debug panics:** `panic(...)` inside `std/array.pmr` reports `std/array.pmr` (showing the caller as `(inlined)` in the stack trace) rather than directly attributing the panic to the caller's `view[i]` line, because `op::index` has a fixed 2-argument signature without `#caller_location`.
  - **Core semantic builtins:** Memory layout, `mem::at`, `sizeof`, ownership/move intrinsics, and `Array` growth remain builtins.

## Verdict: Rejected for Now

**Decision:** Do not add `#inline` to the language at this time.

**Rationale:**

1. **Not justified by `UncheckedSlice` alone.** `UncheckedSlice` is a core prelude primitive right beside `Slice`, already requires a stack-escape rule in `src/check/places.c`, and direct `N_INDEX` lowering is ~30 lines with exact `file:line` debug panics and zero IR overhead.
2. **Language surface cost and misuse risk.** Adding a manual `#inline` keyword permanently expands syntax, formatter, LSP, and documentation surface — and invites premature `#inline` spam from both users and coding agents whenever performance is mentioned, fighting compile times for work `-O2 -flto` already handles on Linux/macOS `--release`.
3. **Better future alternative for the real underlying problem.** The real gap — lack of inlining for tiny functions in `tinygen` and non-LTO C targets (Wasm, MSVC, `--archive`, `--release --stack-trace`) — is better solved later by:
   1. Fixing `gen_inline()`'s `forget_range_facts()` and `local_aliasing` regressions.
   2. Adding **automatic compiler inlining of tiny leaf functions** (e.g., 1–3 statements / ~<=20 AST nodes, non-recursive, non-`#export`) in `gen`, which accelerates `op::index`, `Vec3`, `BitSet`, and small helpers globally with **zero new syntax**.
4. **When to revisit:** Reopen explicit `#inline` only if automatic tiny-function inlining proves insufficient and real workloads require deterministic, author-guaranteed inlining of larger non-leaf functions across `tinygen` and non-LTO C targets.
