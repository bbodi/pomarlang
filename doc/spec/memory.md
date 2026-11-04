# Memory

Memory is manual but almost invisible: values are allocated from arenas,
arenas are freed in bulk, and nothing is ever freed one value at a time.
Users write Go-shaped code. Memory is not an own resource; the ownership
chapter tracks files, locks, and containers of such things, not bytes.

## 1. One image

A program's memory is one contiguous reserved range, the image. Every
arena is carved from it. A pointer is an offset from the image base: 32 bits
on wasm32, where the image is the linear memory, and 64 bits on native,
where the image is one large reservation committed on touch. The two targets
share one model; only the pointer width differs.

Locals live on the machine stack, outside the image; the runtime gives
them the depth of the arena block their function runs in (3a). A container's
memory is where its buffer is, which for an `Array` header on the stack is
usually an arena (3a).

## 2. Arenas

An arena is a bump allocator over a range of the image. Allocation is one
add and one compare. There is no per-value free.

There is always a **current arena**, an implicit context value. Every
allocating operation uses it: `Array(T).with_cap(n)`, `Map(K, V).with_cap(n)`,
`String.with_cap(n)`, string concatenation, `clone`. A function allocates in
the arena of its caller, so returning an allocated value needs nothing
written.

The **global arena** is current when `main` starts and is never reset.
Values that live for the whole program go there by default.

## 3. Arena blocks

```
loop {
    arena {
        let visible = cull(world)       // allocated in the block's arena
        draw(visible)
    }                                   // bump pointer reset, visible is gone
}
```

`arena { … }` makes a new arena current for the block. At the end of the
block the arena is reset and every value allocated inside is gone. Blocks
nest. The cost of a block is two stores.

**Escape rule.** A value declared inside an `arena` block whose type holds
memory cannot leave the block: it cannot be assigned to a binding declared
outside, stored into a place reached from outside, or returned. "Holds
memory" is a property of the type, computed once like own-ness: `Array`,
`Map`, `String`, every pointer type, and any struct or enum containing one.

The check is lexical: each binding knows the arena block it was declared in,
and `set`, `return`, and `push` compare depths. No flow analysis. It is
conservative: a value that merely passes through an inner binding counts as
inner. The fix is to declare the binding outside the block.

Passing a value to a function is not leaving the block, by own included:
`respond(own x, r)` inside an `arena` block is fine. The callee's stores are
its own, and the depth check below catches one that keeps the value.

Three kinds of value are outer, that is, they belong to the enclosing arena:
a value allocated with `in(...)` of an outer place, a value declared outside the block,
and plain data. A struct, enum, or `some`/`ok`/`err` constructor is outer when every
field that holds memory is outer. An immutable `let` of an outer value stays outer. A
`let mut` binding is always inner: it could be set to an inner value later.

To take a value out, make the block an expression (3b), or allocate it where it goes:

```
let result = arena { parse(text) }       // the value moves out, the rest of the block ends
let mut names: Array(Str) = Array(Str).with_cap(8)
arena {
    let line = read_line()
    push(&mut names, in(names) clone(line.trim()))   // allocated in the arena of names
}
```

`clone(x)` deep-copies `x` and everything it holds memory for, into the
current arena, or where `in(...)` sends allocations. Its result shares no memory with `x`.
It is an error for types holding a `*mut` or an own value: the former would alias, the
latter would duplicate a resource.

Str, String, Array, Map and Pool are duplicated, with whatever their elements hold, and so are the
fields of structs, enums and Maybe. A plain `*T` is copied as the pointer.

Own values follow the ownership chapter: they must be consumed before the
block ends, whatever arena they live in.

## 3a. Where a store's memory goes: `in(dest)`

The escape rule is lexical, so it cannot see through a call: a function that
stores through a `*mut` does not know which arena block its caller opened. A
function that allocates and stores the result through a pointer, into a global,
or into a buffer it was handed puts memory where it cannot see the arena.

`in(dest) e` evaluates `e` with its allocations going to the arena that `dest`'s
memory is in. It covers the full following expression: `in(dest) a orelse b`
redirects allocations in both `a` and `b`, just like `in(dest) (a orelse b)`.
Write `(in(dest) a) orelse b` to redirect only `a`.
The destination is a pointer's target, the buffer of an `Array`, `Slice`, `Map`,
`String`, `Str` or `Pool`, or a global. For a container, or a pointer to one, the
buffer decides when it is in an arena or on the stack; a literal, empty or C
buffer has no arena, and then the container's own place does: the field, the
element, the local or the global that holds it. So `grow(a: *mut Array(T))`
allocates beside the buffer even when the header is a local of the function that
opened the block, and `in(app.title)` with a literal title goes where `*app` is.
A pointer to anything else goes by its target. Only allocations move: `mem::depth()`
stays, and an `arena { }` block that `e` opens nests inside the current block,
not inside `dest`'s. A local on the machine stack is in the block its function
runs in: the runtime records the stack pointer at each `arena {`, and the stack
grows down, so a local belongs to the deepest block whose recorded pointer is
above it. A local of the function that opens a block counts as one block up,
even when declared inside it, and so does a local of an inline function called
in it. The C compiler (`--release`, wasm) never inlines a function that takes
the address of a local of its own and may reach an `in(...)`: its locals keep
a frame of their own, below the block's pointer. Calls the compiler makes itself count too: the
`op_fmt` a print runs, the default printer of a struct, the `op_cmp` a sort orders by. Other
memory outside the image (a global, a literal) counts as depth 0. Leaving `e` early by `return`
or `break` ends the redirect too. `clone(x)` allocates in the current arena, so inside `in(...)`
it copies to `dest`'s arena. At depth 0 `in(...)` changes nothing.

```
fn load_assets(app: *mut App, list: *mut Array(Str)) {
    set app.font = in(app) load_font("mono.ttf")
    set *list = in(list) load_list("a.txt")
}
```

The runtime panics for a `dest` whose arena block has ended, for another
thread's memory, and for a global or literal in a thread other than main. A
thread's own locals have a depth like main's.

**Fresh memory.** A value is fresh when this function may have allocated it in
the current arena: the result of `fmt`, `with_cap`, `with_len`, `clone`, `thread::recv`,
`thread::try_recv`, `mem::alloc`, an `Array` literal, an operator on memory, an `arena { }`
expression, or a call of a function returning memory other than a raw `*T` or a
Maybe wrapping a raw pointer (`?*T`, including `?*mut T`); a constructor,
`some`, `ok`, `err` or a builtin view (`slice`, `trim`, `as_str`) of a fresh value; a local
`let` or `set` from one; a binding of `if let`, `if x as V`, `match`, `orelse e`, `for` or a
block's parameters from one, and every message `for` takes from a channel. A parameter, a value
read through a pointer and a literal are not fresh, and neither is what `in(...)` allocates.
A fresh local read inside `in(...)` stays fresh: `in(p) s` allocates nothing, `in(p) clone(s)`
copies. Storing a fresh value through a pointer,
into a global, or into a buffer the function was handed (`set`, `push`,
`insert_at`, `put`, `pool::insert`, `replace`, `mem::write`) is the error
`fresh memory stored through app, whose arena this function cannot see: write
in(app) fmt(dt)`. The hint names what the store lands in: the pointer for `set
p.f`, `set *p` and `mem::write(p, v)`, the container for `push`, `put`, `set
a[i]`, the global for a global. It never names a buffer behind a pointer: `in(app)`
goes where `*app` lives, while `in(app.names)` goes by a buffer that may be older
than `*app` and keep the value longer. A buffer the function made itself is its own arena's, so
`push(&mut local, fmt(x))` is fine; a local that may hold a buffer from elsewhere too, like
`names orelse Array(Str).with_cap(4)`, counts as one it was handed. Like the stack taints the check is lexical
and per function: a callee that stores a value it was handed through a pointer
it was handed is left to the depth check below.

**Known local destinations.** A store through a local pointer or a pool index can omit
`in(...)` when the checker proves that the destination is in the current arena:

```
let mut textures: pool::Pool(Texture) = pool::make(4)
let h = pool::insert(&mut textures, initial_texture)
let checker = make_image()
set textures[h].image = checker
let mut tex = &mut textures[h]
set tex.image = checker
```

Both assignments share the image's pixel buffer. They do not clone it or require
`checker` to be at its last use. Use `clone(checker)` when independent pixels are
wanted, even within one arena.

The checker follows local addresses, builtin indexing and simple constructors,
including helpers returning newly allocated containers or structs of them. It checks
constructor bodies after all functions have been checked, so definition order does
not matter. A local declaration alone does not prove the origin of its buffers.
Unknown function results, buffers read through arbitrary pointers and recursive
constructor summaries remain conservative.

Two more bindings are followed to the container they point into. The element
pointer of `for mut t in &mut c`, `for h, mut t in &mut pool` and `for k, mut v in
&mut map` is in `c`'s buffer. When `c` is proven, `set t.image = checker` is too.
A helper that returns a pointer into one of its parameters, as `*mut T` or `?*mut T`,
is summarized like a constructor. The pointer may be `&mut w.textures[h]`, the `t` of
a loop over `w.textures`, or a parameter handed back, with `w: *mut World` or
`w: World`. At the call the result takes the origin of that argument, so with `w`
proven, `if let mut wall = find(&mut w, "wall") { set wall.image = checker }` passes.
A pointer into a buffer the helper allocated itself is in the caller's arena. `ok`,
`err`, `some` and `x orelse e` are transparent: the result of `locate(&mut w, name)
orelse panic("missing")` is where `locate` says, and `x[i]` on a user type is its
`index_mut` call, so it follows the same rule. These stay unknown: a pointer into an element's own buffer, returns into different
parameters, a pointer reassigned on the way, a recursive helper, and a call through
a function pointer.

The hint `write in(t) clone(checker)` names one fix, a copy of its own. To keep
sharing the value, allocate it where it is made: `let checker = in(w.textures)
make_image()`. The hint says so too.

The proof also accounts for header replacement through writable aliases and helper
calls. Reassignment anywhere in a branch or loop can discard the proof for the
whole binding; this analysis does not attempt to recover an origin after subsequent
writes. Unknown mutators and escaping aliases can discard it too. The ordinary
arena escape rules still apply, and an inner-arena image cannot be shared into an
outer texture. Where the destination is not proven, the existing `in(...)`
diagnostic remains.

When a fresh local cannot be cloned because it holds a `*mut` or an own value,
allocate it with `in(dest)` at its creation instead. The diagnostic points to this
allocation site requirement rather than suggesting an invalid `clone`.

## 3b. Arena expressions

`arena { … }` in expression position is a value: the block runs in an arena of
its own, and its last value moves out to the arena around it, which is where
`in(...)` pointed when the block began, or one block up. The move is the one
`thread::join` makes: buffers in the block's arena are copied with what their
elements hold, everything else is kept. A raw `*T` into the block's arena
cannot be kept: `the value of an arena block points into the block's own arena,
which ends with it`.

```
fn load_font(path: Str) -> Font {
    let glyphs = arena { parse_glyphs(read_font_file(path)) }   // the file bytes die here
    return Font(name = path, glyphs = glyphs)
}
```

## 4. Containers have a fixed capacity

```
let mut names = Array(Str).with_cap(100)
push(&mut names, "a")                   // panics with "Array(Str) full" at 101
```

Capacity is set at creation and never changes by itself. There is no
relocation: a pointer into an array stays valid as long as the array's arena
does. `len` and `cap` are both available; `clear` keeps the capacity.

The same holds for `Map` and `String`. When the capacity is not known, the
idiom is to count first, or to pick a bound and let the panic say when it
was wrong. An `Array` that must get bigger says so where it happens:
`mut a.grow(2 * a.cap())` makes a new buffer in the current arena and
copies the elements over; the old buffer stays where it was, like any arena
memory, and pointers into it keep pointing at the old elements.

`Array(T)`, `Map(K, V)`, and `String` are plain types: copying the header
copies a view of the same buffer, like a Go slice. They are own only when
their element type is own, which the ownership chapter covers.

## 4a. Slices

`Slice(T)` is a view of n elements somebody else owns: a header `{ ptr, len }`, 16 bytes, with no capacity.
It is declared with the other prelude builtins (`pub #builtin struct Slice[T]` in `std/array.pmr`), and it
holds memory like an `Array` does, so the arena rules of sections 3 and 6 apply to it.

```
let mut a = [1, 2, 3, 4, 5]
let s = a.slice(1, 3)                // Slice(int): [2, 3], the buffer is a's
let mut w = mut a.slice(1, 3)     // a writable view
set w[0] = 7                         // a is [1, 7, 3, 4, 5]
fn sum(xs: *[int]) -> int            // *[int] is *Slice(int): reads an Array, a [N]int or a slice
fn fill(xs: *mut [int], v: int)      // *mut [int]: writes elements, cannot change the length
```

**Fields.** `ptr` and `len` are public fields of the type and read and write like a struct's. `ptr` is
declared `*mut T`, so the deep read-only rule (mutation chapter, section 5) does the rest: through a `let`
binding or a `*[T]`, `s.ptr` reads as a `*T` and no element can be set; through `let mut` or `*mut [T]` it is a
`*mut T`. Nothing about `ptr` or `len` is `#unsafe`: writing `len` can break the bounds checks of that header, and of
nothing else. `s[i]` is checked against `s.len`, whatever the buffer holds. A `Slice` cannot be built from its fields.

**Mutability** is the language's own, there is no second slice type. `*[T]` is a read-only view and
`*mut [T]` lets elements and the header's fields be written, with the marks a `*mut Array(T)` takes (`&mut a`,
`mut p`). `a.slice(i, j)` gives a read-only view, `mut a.slice(i, j)` and `mut p.slice(i, j)` a writable one,
so a view of read-only data never comes back writable: `let mut w = a.slice(1, 3)` with the mark missing, and
returning or storing such a view, is the error `read-only value cannot be stored as Slice(int): it holds a *mut`.

**Conversions.** At a parameter `*[T]` or `*mut [T]` (and, by value, where a `Slice(T)` is expected and the
source is an `Array(T)`) these convert:

| Argument                          | to `*[T]`        | to `*mut [T]`                         |
|-----------------------------------|------------------|---------------------------------------|
| `Array(T)`, `[N]T`, a slice       | yes              | from a writable source: `&mut a`, `mut p` |
| `Str` (`T` is `u8`)               | yes              | never: a literal lives in read-only memory |
| `String` (`T` is `u8`)            | yes              | from a writable String                |

The callee gets a header of its own: writing its `len` or `ptr` never changes the source's header, only element
writes reach the shared buffer. (A read-only `*[T]` cannot write either, so the compiler passes the source's header
itself, whose first two words are a slice.) A `[N]T` has no header, so it always gets one, `{ address, N }`.
A slice of own elements does not exist: `no slice of own elements`.

**Operations.** `len` (function and field), `s[i]`, `for x in s`, `for i, x in s`, `for p in &s`,
`for mut p in &mut s` (writable source only), `ptr_at`, `ptr_at_mut`, `get`, `last`, `ptr`, `byte_size`, `as_bytes`,
`as_str` for `Slice(u8)`, `sort`, `sort_by` and `slice` work as they do on an `Array`. `clone(s)` is a new `Array(T)` of its
own. `cap`, `push`, `pop`, `clear`, `resize` and the like are `Array` only, and `s.push(x)` is an error.
`Str.slice` and `String.slice` still give a `Str`. Like an `Array`, a `Slice` does not print.

## 4b. Measuring

The runtime counts as it allocates, on every build: one increment and one
compare per allocation. `mem::` reads the counters, with no import and no
mark:

```
mem::used()      // bytes the current arena block holds now
mem::peak()      // the most it has held since it was entered
mem::allocs()    // allocations on this thread so far; two reads bracket a piece of code
mem::depth()     // 0 in the global arena, one more per enclosing block
```

`web::frame()` (std/web) is the same for the frame that ran last: its
milliseconds, the bytes its arena block held at its end, and the allocations
it made. The pattern section 5 warns about, temporaries in a long loop
outside any block, shows as `mem::used()` growing at depth 0 while
`mem::peak()` of each frame stays flat.

Time is `std/time`: `time::now()` and `Duration`, whole nanoseconds on the
monotonic clock. Time per function is not measured here: the native binary
keeps frame pointers and its symbols (`--stack-trace` keeps them in
`--release` too), so `perf record -g` and its report work on it as they are.

## 5. Long-lived state

State created once and mutated in place lives in the global arena with no
waste. The pattern that leaks is creating temporaries in a long-running loop
outside an `arena` block: each iteration bumps the global arena and nothing
moves it back. Two fixes, both local: wrap the loop body in `arena { }`, or
create the container once outside the loop and `clear` it each round.

A frame loop is the same loop written for you: `web::run(&mut state, frame)` (`std/web`) runs every call
of `frame` in an `arena` block of its own, natively, under node and in a browser, where the
page calls it once per animation frame after `main` has handed over. A frame's allocations are
gone before the next frame, and what lasts lives in the state, so the escape rule's runtime half,
the depth check, catches a frame that keeps its own memory without `in(state)`. In a browser `main`
never resumes: its frames and its arena depth stay as they were at the call, so a frame sees the
same depth as natively.

Objects that come and go for the life of the program need slot reuse: a
`Pool(T)`. `Pool` and `Handle` are builtin types of `std/pool`, declared there
with `#builtin` (no fields, no bodies: the compiler supplies the code, so a
program with many kinds of pool compiles like one). Indexing and the loops
are the language's own overloading (functions chapter, section 3a) applied to
the builtin `index`, `index_mut`, `each` and `each_mut`.

```
import "std/pool"
let mut ships: pool::Pool(Ship) = pool::make(1000)   // fixed capacity; full panics
let h = pool::insert(&mut ships, Ship(...))          // h: pool::Handle(Ship)
set ships[h].hp -= 10                                // index_mut by handle
let s = pool::remove(&mut ships, h)                  // the value comes back, the slot is reused
ships.has(h)                                         // false once removed
for h, mut s in &mut ships { }                       // live slots in order, h and s
for c in pool::free(own conns) { close(own c) }      // a pool of own values is drained like an Array
```

A `Handle(T)` is a slot index and the slot's generation. Removing an
element moves the generation on, so an old handle to a reused slot panics
with `stale handle: its element was removed` instead of reading the slot's
next tenant. A handle indexes pools of its element type only, and compares
with `==` (`std/pool` declares `op_eq`) or `eq`. Slots never move, so a pointer to an element stays valid
until the element is removed. `Pool(T)` is own when `T` is (ownership
chapter: an instance of a generic struct takes its own-ness from its
fields), so a pool of own values must be drained with `free`; `clear` is an
error for them. `clone(pool)` copies the live elements with it. The elements
live in raw storage the runtime allocates when the pool is made.

## 6. Pointers

`*T` and `*mut T` point anywhere in the image. They are not checked for
lifetime: a pointer into an arena block that has ended reads whatever the
next use of that memory put there. This is a logic bug, not corruption, and
the escape rule makes it hard to write by accident. Pointers into fixed
containers never go stale.

### Pointers into locals

`&x` of a local, a parameter or a pattern binding points into the function's
stack frame, and so do `&x.field` and `&a[i]` of a local `[N]T`. Such a
pointer may sit in other locals and be passed to calls. It cannot be
returned, stored through a pointer or into a global, or pushed into a
container: `this points into a local variable, which ends with the function`.
The check is lexical and runs at compile time. A local that took such a
pointer, by `let` or `set`, carries it on. A call whose result holds a `*T`
is assumed to hand back any pointer argument. A result of `Str`, `Array`,
`String` or `Map` never points into a stack frame through that rule, so it is not affected by it.
The one way to get such a result that does is a view of a fixed array, below.

### Views of local arrays

`x.slice(i, j)` of a fixed array `[N]T` (or of a pointer to one) is a `Slice(T)` whose buffer is the array
itself, bounds-checked against `N`. So is a `[N]T` passed where `*[T]` is wanted, when the call returns memory. When the array lives in the frame (a local, a parameter or a pattern
binding, a field or element of one, a temporary, or behind a pointer the check knows points into the frame),
the view must not outlive the function. This is a second taint, next to the pointer one, and it follows the
view in any type that holds memory, because a `Str` made from it with `Str.from_bytes`, or a struct holding
it, points into the frame as much as the `Slice` does:

- the source is `x.slice(i, j)` of a stack `[N]T`, and `&x` or `&x[i]` of a stack fixed array;
- a local that was `let` or `set` from a view carries it on, so do fields of a local struct;
- any call that receives a view, as an argument, receiver or inside a struct literal, and returns something
  that holds memory, returns a view. `clone(v)` and `fmt(...)` make fresh memory and do not;
- it cannot be returned, stored through a pointer, into a global or pushed into a container:
  `this is a view of a local array, which ends with the function`.

A pointer to a local `Array` or `Str` header is not a view: `name_of(&names, 3)` returns a `Str` into the
header's arena buffer, and stays allowed, and so is the `Slice` of a local `Array`, whose buffer is in the arena
too. A slice is a pointer for the depth check as well: storing one cut from an inner arena's array into a global
panics like an `Array` does. A fixed array behind a pointer parameter, a global array and the
elements of an `Array(T)` are not in the frame, so `Str.from_bytes(e.text.slice(0, e.n))` with `e: *Event` is
fine. The check is lexical and per function: a callee that stores a view it was handed is not seen.

### The depth check (debug builds)

The escape rule is lexical, so it cannot see through a call: a function that
stores an `Array` into a global does not know it was called inside an `arena`
block. A debug build checks the store instead.

The depth of any pointer is computable from its address. Native: `(addr -
image) >> 34`, one subtraction and a shift. wasm32: region 0 is the first
1 GB of the image and every other depth owns 192 MB, so one compare and a
division by a constant. A local on the machine stack has the depth of 3a. Any
other address outside the image (a C pointer, a string literal) has no depth
and is ignored.

On every store of a value that holds memory (a pointer, `Array`, `String`,
`Str`, `Map`, or a struct, enum, `?T`, `T or E` containing one, field by
field) into a place that lives in the image or is a global, the generated
code checks that the value is not deeper than the place. A global counts as
depth 0, and so does the state `web::run` hands its frames. A value built from plain data, such as a struct of numbers, is not
checked. The stores checked are `set` to a place behind a pointer, a field
of one, an index, or a global; `push`, `insert_at`, `put` (key and value),
and `replace`. Stores into plain locals are not checked: the lexical rule
covers them. A store through a pointer to a local is checked against the
deepest block the local may be in. A local in the frame of the function that
opened the next block may be declared inside it, so it takes values from the
last of the blocks that function opened in a row; any other local has the depth
of the block its function runs in. `rt_arena_push` gets the top of the opener's
frame to tell them apart: natively the frame pointer, as tinygen keeps every
local below it; in a C build (wasm, `--cc`) the end of the highest local whose
address is taken. So a local of `main` takes values from the blocks `main`
opened, and a value from a block a callee opened panics, whether `main` opened
one or not (test/ok/abort_depth_stack, abort_depth_stack_callee). A store through a pointer to a
global, whose address is outside the image, is not checked.

```
#unsafe let mut cache = Array(int).with_cap(4)
fn remember() { let mut t = Array(int).with_cap(4); #unsafe set cache = t }
arena { remember() }
// panic: value from arena depth 1 stored into depth 0 (a global), allocate it with in(...)
```

Each thread has arenas of its own (threads chapter). A thread's own memory stored into memory of
another thread, or into a global, panics: `value from a thread's arena stored outside it: the
arena ends with the thread`. Memory of another thread stored into the thread's own is older, and
passes. Within one thread's memory the depths compare as above.

The check looks at the pointers a value holds, not at what they point to:
elements were checked when they were stored. Release builds (`--release`) have
no check and no cost.

### Poisoning (debug builds)

A debug build fills the memory an `arena` block frees with `0xDD`, so a stale
pointer reads obvious garbage instead of the next tenant's data or zeros.
Allocation still returns zeroed memory (`Array(T).with_len(n)`, `Map` and `Pool`
rely on it): memory that was poisoned is zeroed when it is handed out.
Release builds zero at the end of the block as before.

## 7. Globals

`let x = v` and `#unsafe let mut x = v` at the top of a module declare a global. Its storage is
in the image's static area, allocated at program start, and the initializer's allocations go to
the global arena.

## 8. Errors

| Message                                          | Section |
|--------------------------------------------------|---------|
| `this value holds memory of an inner arena block and cannot leave it: make it the value of an arena expression, x = arena { ... }, or allocate it with in(...)` | 3 |
| `fresh memory stored through app, whose arena this function cannot see: write in(app) fmt(dt)` | 3a |
| `fresh memory stored through t, whose arena this function cannot see: write in(t) clone(checker) for a copy of its own, or allocate it with in(...) where it is made to share it` | 3a |
| `fresh memory stored into the global current, which outlives every arena block: write in(current) f` | 3a |
| `in takes a pointer, a global, or an Array, Slice, Map, String, Str or Pool, not int` | 3a |
| `in(...) of memory whose arena block has ended` (runtime panic) | 3a |
| `the value of an arena block points into the block's own arena, which ends with it` (runtime panic) | 3b |
| `cannot clone Viewer: it holds a *mut`           | 3       |
| `cannot clone Array(own File): it is own`        | 3       |
| `Array(Str) full`  (runtime panic)               | 4       |
| `read-only value cannot be stored as Slice(int): it holds a *mut` | 4a |
| `no slice of own elements`                       | 4a      |
| `upload takes *mut [u8], a Str is read-only`     | 4a      |
| `this is a view of a local array, which ends with the function` | 6 |
| `value from arena depth 1 stored into depth 0, allocate it with in(...)` (debug panic; `(a global)` after the depth for a global) | 6 |
| `value from a thread's arena stored outside it: the arena ends with the thread` (debug panic) | 6 |

## 9. Implementation

- The runtime is the image reservation, a stack of arena bump pointers, and
  the current-arena pointer. On wasm32 the image is the linear memory and
  growth is `memory.grow`. On native it is one `mmap` with no reservation of
  physical pages. The whole runtime is a few dozen lines, with no malloc.
- `arena { }` compiles to: push the current bump pointer and the caller's
  stack pointer, run the block, pop it.
- "Holds memory" is one bit on every type, set when the type is built.
- The depth check calls `rt_depth_check` (or `rt_depth_check_static`) once
  per pointer in a stored value. Debug builds call `rt_debug_on` at start, which
  turns poisoning on.
- The escape check needs each binding's arena depth, an integer stored next
  to the binding, and a compare at `set`, `return`, and container inserts.
