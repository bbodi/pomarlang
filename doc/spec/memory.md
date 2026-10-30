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

Locals whose address is taken live in a stack arena inside the image, so
every pointer, including a pointer to a local, is an image offset.

## 2. Arenas

An arena is a bump allocator over a range of the image. Allocation is one
add and one compare. There is no per-value free.

There is always a **current arena**, an implicit context value. Every
allocating operation uses it: `Array(T, cap = n)`, `Map(K, V, cap = n)`,
`String(cap = n)`, string concatenation, `copy`. A function allocates in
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
`Map`, `String`, every pointer type, and any struct or union containing one.

The check is lexical: each binding knows the arena block it was declared in,
and `set`, `return`, and `push` compare depths. No flow analysis. It is
conservative: a value that merely passes through an inner binding counts as
inner. The fix is to declare the binding outside the block.

To take a value out, copy it into the enclosing arena:

```
let mut result = none
arena {
    let parsed = parse(text)
    set result = copy(parsed)           // allocated in the enclosing arena
}
```

`copy(x)` deep-copies `x` and everything it holds memory for, into the
enclosing arena (the global arena when there is none). It is an error
for types holding a `*mut` or an own value: the former would alias, the
latter would duplicate a resource.

Own values follow the ownership chapter: they must be consumed before the
block ends, whatever arena they live in.

## 4. Containers have a fixed capacity

```
let mut names = Array(Str, cap = 100)
push(&mut names, "a")                   // panics with "Array(Str) full" at 101
```

Capacity is set at creation and never changes. There is no growth and no
relocation: a pointer into an array stays valid as long as the array's arena
does. `len` and `cap` are both available; `clear` keeps the capacity.

The same holds for `Map` and `String`. When the capacity is not known, the
idiom is to count first, or to pick a bound and let the panic say when it
was wrong.

`Array(T)`, `Map(K, V)`, and `String` are plain types: copying the header
copies a view of the same buffer, like a Go slice. They are own only when
their element type is own, which the ownership chapter covers.

## 5. Long-lived state

State created once and mutated in place lives in the global arena with no
waste. The pattern that leaks is creating temporaries in a long-running loop
outside an `arena` block: each iteration bumps the global arena and nothing
moves it back. Two fixes, both local: wrap the loop body in `arena { }`, or
create the container once outside the loop and `clear` it each round.

Objects that come and go for the life of the program need slot reuse: a
`Pool(T)`. It is not builtin: it is ordinary code in `std/pool`, written
with the language's own indexing and loop overloading (functions chapter,
section 3a).

```
import "std/pool"
let mut ships: pool::Pool(Ship) = pool::make(1000)   // fixed capacity; full panics
let h = pool::insert(&mut ships, Ship(...))          // h: pool::Handle(Ship)
set ships[h].hp -= 10                                // index_mut by handle
let s = pool::remove(&mut ships, h)                  // the value comes back, the slot is reused
ships.has(h)                                         // false once removed
for h, mut s in ships { }                            // each_mut: live slots, h and s
for c in pool::free(own conns) { close(own c) }      // a pool of own values is drained like an Array
```

A `Handle(T)` is a slot index and the slot's generation. Removing an
element moves the generation on, so an old handle to a reused slot panics
with `stale handle: its element was removed` instead of reading the slot's
next tenant. A handle indexes pools of its element type only, and has no
`==`: `a.eq(b)`. Slots never move, so a pointer to an element stays valid
until the element is removed. `Pool(T)` is own when `T` is (ownership
chapter: an instance of a generic struct takes its own-ness from its
fields), so a pool of own values must be drained with `free`; `clear` is an
error for them.
The elements live in raw storage inside the pool, so `Pool(T)` needs
nothing from the compiler but `#sizeof`, `#cast` and `#array`.

## 6. Pointers

`*T` and `*mut T` point anywhere in the image. They are not checked for
lifetime: a pointer into an arena block that has ended reads whatever the
next use of that memory put there. This is a logic bug, not corruption, and
the escape rule makes it hard to write by accident. Pointers into fixed
containers never go stale.

## 7. Statics

`static x = v` and `static mut x = v` declare a global. Its storage is in
the image's static area, allocated at program start, and the initializer's
allocations go to the global arena.

## 8. Errors

| Message                                          | Section |
|--------------------------------------------------|---------|
| `parsed holds memory and cannot leave the arena block, use copy` | 3 |
| `cannot copy Viewer: it holds a *mut`            | 3       |
| `cannot copy Array(File): elements are own`      | 3       |
| `Array(Str) full`  (runtime panic)               | 4       |

## 9. Implementation

- The runtime is the image reservation, a stack of arena bump pointers, and
  the current-arena pointer. On wasm32 the image is the linear memory and
  growth is `memory.grow`. On native it is one `mmap` with no reservation of
  physical pages. The whole runtime is a few dozen lines, with no malloc.
- `arena { }` compiles to: push the current bump pointer, run the block,
  pop it.
- "Holds memory" is one bit on every type, set when the type is built.
- The escape check needs each binding's arena depth, an integer stored next
  to the binding, and a compare at `set`, `return`, and container inserts.
