# Memory

Every allocation names an allocator. Only `#alloc` code obtains memory from the OS; ordinary code allocates in
the arenas and heaps made during setup. A full arena or heap fails instead of growing; a debug build first lets
it run past its cap and says so (§13). C libraries retain their own memory management, declared with `#alloc`
on allocating externs.

The arena and the heap are ordinary pomar code, in `std/mem.pmr` and `std/heap.pmr`. The compiler has no
special support for them: no builtin types, no builtin functions, no conversions.

## 1 Arenas, heaps and `#alloc`

`#alloc` marks code that gets memory from the OS: it makes an arena or a heap. Allocating inside one is not
`#alloc`. It only needs an allocator, passed like any `*mut` value.

```
#alloc fn main() {
    let mut level_arena = #alloc mem::Arena.create(256 * mem::MB)   // level data, freed per level
    let mut frame_arena = #alloc mem::Arena.create(16 * mem::MB)    // one frame's work
    let mut level = mut level_arena.allocator()
    let mut world = load_world(&mut level, "e1m1.wad")               // allocates inside an arena: no #alloc
    run_game(&mut world, &mut level_arena, &mut frame_arena)         // not #alloc: it can't grow anything
}
```

- An `#alloc fn` may call `#alloc` functions. No other function may.
- Every call of an `#alloc fn` carries the mark: `#alloc f(...)`, as `#unsafe f(...)` does. So the call site
  shows that memory comes from the OS, as the README's token rule asks.
- `main` may be declared `#alloc`. A global initializer cannot call an `#alloc` function.
- A function pointer type carries the mark in the declaration's order: `*#alloc fn(A) -> R`. An `#alloc fn`
  fits only such a type, and a plain function fits both. A call through a `*#alloc fn` needs the `#alloc`
  mark and an `#alloc` caller, as a direct call does. So `http::serve` handlers, `thread::spawn` functions and
  allocator handlers (§2), all plain `*fn` types, can't ask the OS for memory. A `web::run` frame is a
  `*#alloc fn`: in a browser all work after `main` runs in it, GPU uploads included.
- An inline function that calls an `#alloc` function is `#alloc` itself, like any function. A `#block`
  body is checked in the function it is written in.

## 2 The Allocator interface

Every function that allocates takes `allocator: *mut mem::Allocator`. It doesn't know what is behind it: an
arena, a heap, or an allocator the program wrote itself. An allocator is a handler
function plus the state it works on, and the handler answers every request.

```
// std/mem.pmr
// What an allocating call asks an allocator for. Only a handler sees it.
pub enum Request {
    Alloc { size: int, align: int },
    // old_size: how many bytes to keep, and for an arena whether memory is its last allocation
    Resize { memory: ?*mut u8, old_size: int, new_size: int, align: int },
    Free { memory: *mut u8 },
    FreeAll,
    IsOwner { memory: *mut u8 },
}

// An allocator: a handler function and the state it works on. loc is the line that asked.
pub struct Allocator {
    pub handler: *fn(state: *mut u8, request: Request, loc: SourceCodeLocation) -> ?*mut u8,
    pub state:   *mut u8,
}
```

- **Callers never build a Request.** `mem::alloc_bytes(allocator, size, align)`,
  `try_alloc_bytes` (an option, none when there is no room), `resize_bytes`, `free_bytes(allocator, p)`,
  `free_everything` and `owns(allocator, p)` do, as do `alloc[T]`, `new`, the containers' `ensure_cap` and `free`.
  `Free` carries no size: an arena ignores frees and a heap keeps each block's size in front of it.
- **The call site.** Arenas and heaps are not Allocators. Each gives one: `mut frame_arena.allocator()`. Keep
  it in a local and pass `&mut frame` to allocating calls, or `mut allocator` for a pointer. Every allocating
  call keeps its mark: `fmt(mut allocator, ...)`.
- **No implicit context.** The allocator is never hidden state. It is always an argument, so every
  allocating call shows it.
- **The contract.** `Alloc` returns aligned, zeroed memory, or `none` when there is no room. `Resize` keeps
  `old_size` bytes, zeroes the new ones, and may move. `Free` and `FreeAll` give memory back; an arena ignores
  `Free`, and both answer `none`. A `none` from `Alloc` or `Resize` panics at the call site (`try_alloc`
  and `try_alloc_bytes` hand it to the caller instead), with the allocator's name when it has one:
  `allocation of 2097152 bytes failed: frame is full`.
- **`IsOwner`** asks whether `memory` came from this allocator: the answer is `memory` for yes and `none`
  for no. `ensure_cap` and `free` ask it before they resize or free (§6). An allocator that can't tell answers
  yes, which leaves that check off. A wrapper passes the question to its parent.
- **No OS memory behind the interface.** `handler` is a plain `*fn`, not `#alloc` (§1). So a custom
  allocator can't call malloc or reserve memory after setup. It hands out memory it got from an arena or a
  heap, and the "no growth after setup" target holds for every allocator.
- The allocator a type gives points at it: keeping the arena or heap where it is, and alive, while the
  Allocator is in use is the programmer's job.

## 3 Arenas

`mem::Arena` is a bump allocator over one reserved range. It is a plain value: a
copy is a second arena over the same bytes, so pass `*mut mem::Arena` instead of copying one. Its memory goes
back to the OS when the program ends.

```
let mut frame_arena = #alloc mem::Arena.create(16 * mem::MB)
let mut frame = mut frame_arena.allocator()
fn frame_title(allocator: *mut mem::Allocator, frame_number: int) -> String {
    return fmt(mut allocator, "Frame ${frame_number}")
}
frame_title(&mut frame, 3)        // allocates through the arena's Allocator
mut frame_arena.free_all()        // everything in it is gone; the cap stays
mut frame_arena.free_all(release = true)   // the same, and its pages go back to the OS
```

- `Arena.create(cap, commit_now = false, name = "")` reserves the address space. With `commit_now` every page
  is made usable at once, so running out of memory can only happen at setup. Debug messages name the arena
  `name`, or "the arena reserved at main.pmr:12".
- A new arena's bytes are zero already, so an allocation touches only the pages it reuses: a large `with_cap`
  costs no memory until it is filled.
- Allocating needs only its Allocator. `free_all`, `temp_begin` and `usage` need the arena itself.
- The owner frees an arena at its cycle boundary. Helpers allocate from it and never free it.
- `free_all` keeps the pages, so an arena reset every cycle does not fault them in again. `free_all(release = true)`
  gives every page past the first back to the OS, also those left by an earlier `temp_end`, `free_all` or
  `commit_now`. The range, the cap and the `usage()` counts stay, and new allocations are zeroed as always.
  Use it after a rare large load. `FreeAll` through an Allocator never releases.
  - Linux drops the pages at once (`MADV_DONTNEED`). macOS takes them when it needs them, so a release build's
    stale pointer can read old bytes until then. Windows decommits them, and a later allocation commits them again.
  - On wasm, where memory cannot shrink, `release` does nothing more than `free_all`.
- `a.usage()` gives a `mem::Usage`: the cap, the bytes in use, the most it held, its allocation and reset counts, and its
  reach, the furthest byte it handed out. `mem::print_usage()` prints the cap, peak and resident bytes of every arena and heap.
  A debug build prints more at exit (§13).

**Temporary memory** inside a cycle uses `temp_begin` and `temp_end`. The `mem::Temp` is own, so the
checker makes every path end it, as it does for a file:

```
fn summarize(results: *mut mem::Allocator, arena: *mut mem::Arena, path: Str) -> Summary | IoError {
    let mut allocator = mut arena.allocator()
    let own before_parse = mut arena.temp_begin()
    let bytes = os::read_file(&mut allocator, path) orelse read_error {
        mem::temp_end(own before_parse)                 // without it: before_parse not consumed
        return read_error
    }
    let document = parse_document(&mut allocator, bytes)   // 5 MB, gone at temp_end
    let summary = Summary(title = clone(mut results, document.title))
    mem::temp_end(own before_parse)                     // everything allocated since temp_begin is gone
    return summary
}
```

- A `mem::Temp` is an own value: the arena and its position. It ends in one of two ways:
  - `mem::temp_end(own t)` frees everything allocated since `temp_begin`.
  - `mem::temp_keep(own t)` keeps that memory. It is for a path whose work should stay, such as the success
    path of a load whose error paths rewind.
- `temp_end` frees everything allocated after `temp_begin`, a result included. So a result goes to another
  allocator, as `results` here, or is allocated before `temp_begin`. The debug check traps a later read of a
  result freed this way.
- `temp_end` of a Temp above the arena's current position panics: temporary memory ended out of order. `own`
  checks that each Temp ends, not the order; this check catches the order.

## 4 Heap: long-lived data of unknown size

An arena only bumps. Data that lives for many cycles and has no known size goes
in a `heap::Heap`. Examples are the LSP's open paths and texts, and an editor's buffers. A heap is a bounded
allocator with free: TLSF, O(1) both ways, written in pomar like the arena.

```
import "std/heap"
let mut documents_heap = #alloc heap::Heap.create(1 * mem::GB)
let mut documents = mut documents_heap.allocator()
let saved_path = clone(&mut documents, path)             // a copy in the heap
let full_path = fmt(&mut documents, "${dir}/${name}")    // or built there directly
saved_path.free(&mut documents)                          // gives saved_path's bytes back
```

- A heap gives an Allocator like an arena, so any allocating function can build straight into it.
- `xs.free(mut allocator)` gives back the one buffer of an Array, a String or a Str (§6). On an arena it does
  nothing. There is no deep free: what the elements hold is freed one by one, by whoever knows it.
- `heap::free(&mut h, p)` frees a pointer the heap handed out; `mut h.free_all()` empties the heap, and
  `mut h.free_all(release = true)` also gives its pages back to the OS (§3).
- Scratch that a function throws away stays in the allocator it was given. On an arena it dies at the next
  `free_all`. On a heap it stays until freed. Which allocator each call gets is the caller's choice (§11),
  and each std function's `cost:` line says what it leaves behind.
- `free` brings back per-value lifetimes, and with them use-after-free and double free. The debug check traps
  a stale pointer at its first use. A double free panics.
- A full heap fails like any allocator. What it needs is its reach, not its peak: the peak counts the blocks
  in use, headers included, and the reach adds the holes between them (§13).

## 5 Custom allocators

A program writes its own allocator as a handler over its own state. This one counts what passes through and
lets a heap do the work. A visualizer would record `loc.file` and `loc.line` the same way.

```
struct Tracker { parent: mem::Allocator, allocations: int, frees: int, requested_bytes: int }

// state is what the Allocator was made with; request is what this call must answer; loc is who asked
fn track_request(state: *mut u8, request: mem::Request, loc: SourceCodeLocation) -> ?*mut u8 {
    let mut tracker = #cast(*mut Tracker, state)
    if request as mem::Request.{
        Alloc => {
            set tracker.allocations += 1
            set tracker.requested_bytes += request.size
        }
        Free => set tracker.frees += 1
        else => {}
    }
    return tracker.parent.handler(mut tracker.parent.state, request, loc)   // the parent does the work
}

#alloc fn main() {
    let mut documents_heap = #alloc heap::Heap.create(1 * mem::GB)
    let mut tracker = Tracker(parent = mut documents_heap.allocator(), allocations = 0, frees = 0, requested_bytes = 0)
    let mut tracking = mem::Allocator(handler = track_request, state = #cast(*mut u8, &mut tracker))
    run_editor(&mut tracking)                    // everything it allocates goes through track_request
}
```

- `mem::Allocator` is an ordinary struct, so a wrapper calls its parent's handler directly. No std function
  stands in between. The arena's and the heap's own handlers are written the same way.
- `state` is untyped, so each handler casts it back with `#cast`. A grep for unchecked operations finds it.
- `track_request` passes every request on, `IsOwner` included, so the ownership and debug checks still work
  through it.

To see who allocates what, and how long it lives, build with `--memtrace` (see "Tracing: --memtrace" below)
instead of wrapping allocators: it records every arena and heap, with each call's chain, and changes no code.

## 6 Containers

`Array`, `Map` and `String` stay, with a fixed capacity. A container doesn't remember its allocator: `push`,
`ensure_cap` and `free` take it.

```
let mut scores = Array[int].with_cap(mut allocator, 100)
push(&mut scores, mut allocator, 1)        // past 100 it grows through allocator, to 200
if not mut scores.try_push(1) { }          // never allocates: false when full
mut scores.ensure_cap(mut allocator, 200)  // a Resize request; nothing when the capacity is 200 already
scores.free(mut allocator)                 // a Free request for its buffer
```

- `push`, `insert_at`, `put` and `push_str` take an allocator and grow the container to twice its capacity when full; `try_push`, `try_insert_at`, `try_put` and `try_push_str` never allocate and return `false` when full.
- The header stays as it is: a pointer, a length and a capacity. Because a container does not store its allocator, every allocating operation (`push`, `ensure_cap`, `free`) names the allocator explicitly. Zig's `ArrayList` works this way since 0.15.
- `free` on an Array, a String or a Str gives back that buffer only. An `Array[String]` frees its strings
  first, one by one, then itself. An Array of own elements frees in a loop that hands each one out first:
  `for x in free(own xs, mut allocator) { close(own x) }` (ownership chapter, 5).
- Passing the wrong allocator would corrupt a heap. `ensure_cap` and `free` ask the allocator with `IsOwner` (§2)
  and panic when the buffer isn't its: `the buffer does not belong to this allocator`. For an Array and a
  Map the compiler supplies both, and a release build leaves the question out.
- `Slice` and `Str` stay views.
- An `ensure_cap` or a `push` that moves the buffer leaves a pointer or slice into the old one stale. A heap frees the old buffer;
  an arena keeps its bytes, which a release build leaves as they were and a debug build lets die (Debug
  checks below). Either way, not keeping such pointers is the programmer's job. The same holds after `free`
  of an Array or a Map: an arena keeps the bytes, and a debug build lets them die.
- A list literal of constants (`[1, 2, 3]`, `let OPS: Array[Op] = [...]`) is static data, in no
  allocator: clone it before changing or growing it, and a `let mut` over it, global or local, is a check error.
  A write that still reaches it, through a struct field or a call result, changes static data: a later use of
  the same list can read the new value. A list literal with run-time values is a `[N]T` value, and
  `clone(mut allocator, [width, height])` makes an Array of it.
- Std functions that return an Array only to be looped over are `#block` iterators, as `split_byte` is:
  `split`, `lines`, `split_whitespace`. A form that takes an allocator stays where a caller keeps the result.

### Views of stack memory

A local `[N]T` and a by-value fixed-array parameter live in the current frame. The checker follows their
`.slice(i, j)` views and addresses of stack locals through local bindings, built-in result and optional
constructors, aggregate literals, branches, blocks and `orelse`. Returning a tracked reference, assigning it
through a caller-owned pointer or storing it in a longer-lived container is an error. Views into an arena
buffer or a fixed array borrowed from the caller can be returned. Clone a view when it must outlive its source.

| Check | Coverage |
|---|---|
| Compile time, all targets | Direct stack escapes within one function, ownership consumption and scoped arena temporaries. A user function or foreign call can hide the origin of a returned reference. |
| Recorded pointer stores, native debug | The runtime traps uses after free, reset or a moving grow for recorded pointer slots, including deep-cloned fields and aligned recorded locals on a live peer thread. |
| Unrecorded copies and wasm debug | Tracked allocators fill dead bytes with `0xDD`. Local aggregate copies, values passed by value and foreign stores can retain a stale pointer without a trap. |
| Release | The same compile-time checks apply. No runtime store records, pointer poisoning or dead-byte fill. |

## 7 Interpolation and `#text`

`"${}"` keeps its syntax. Where the pieces are written straight out, nothing is built. Where the result is a
String used after the line, the String needs a buffer, so it goes through `fmt` with an allocator.

```
println("took ${ms}ms")                   // written to stdout piece by piece
log::warn("retry ${i} of ${max}")         // log takes a #text: written piece by piece, nothing built
assert(ok, "got ${n}")                    // written only when the assertion fails
panic("bad ${x}")                         // written to stderr piece by piece
let greeting = fmt(mut frame, "hi ${name}")   // a String, its buffer from frame
let greeting = "hi ${name}"               // error: this String needs a buffer, write fmt(mut frame, "hi ${name}")
```

A function takes a template with a `#text` parameter:

```
pub fn warn(message: #text) { eprintln("WARN ", message) }
```

At `log::warn("retry ${i} of ${max}")` the compiler generates:

```
Writer w = Stderr;
rt_w_bytes(&w, "WARN ", 5);
rt_w_bytes(&w, "retry ", 6);     // the literal's pieces, one write each
rt_w_i64(&w, i);
rt_w_bytes(&w, " of ", 4);
rt_w_i64(&w, max);
rt_w_bytes(&w, "\n", 1);
rt_out_end();
```

- A `#text` parameter makes the function inline, as a `#block` parameter does. Where the body uses
  `message`, the compiler writes the literal's pieces one by one, as `println` writes its arguments.
- A `#text` value can only be passed on: to `print`, `println`, `eprintln`, `panic`, `assert`, `fmt`, a
  Writer, or another `#text` parameter. It can't be stored, returned or compared.
- A `#text` parameter accepts a literal with `${}`, a `Str` or a `String`.
- An interpolated literal is allowed only where a `#text` is taken: those builtins and user `#text`
  parameters. Anywhere else it is the error above.
- `panic` and `assert` never need memory, so they work with every arena and heap full.
- While `fmt` runs, its Writer holds the allocator it was given and grows its String through it.
- `std/log` writes each line whole, so lines from threads never mix. It writes `message` into a fixed 4 KB
  line buffer through a Writer variant, `Writer.FixedBuffer`. A longer line is cut.

## 8 Threads and channels

Nothing is copied between threads behind the program's back. A message or a result is a bit copy, and
the memory it points at stays where it is.

- `spawn` is `#alloc`, since it makes a 64 MiB stack. Worker threads start during setup.
- A thread gets no arena of its own. Its argument carries the arenas or allocators it uses, made by the
  spawner: `thread::spawn(render_rows, RowJob(arena = &mut arenas[i], ...))`. A job that carries an arena by
  value owns that copy: the spawner doesn't use it afterwards.
- `join(own worker)` hands over the result as it is. Memory the result holds came from an allocator the
  caller gave the thread.
- `Channel[T].make(mut allocator, cap)` takes its slots from an allocator.
- `send` copies the message bits, as any plain value is copied. A `Str`, an `Array` or a `*T` in a message
  still points at the sender's memory. `recv`, `try_recv` and `for message in channel` take no allocator.
- An own message is handed over by `send` and consumed by its receiver. A channel of own messages is own:
  `for message in consume(own channel)` ends it ([threads §4](threads.md)).
- An arena or a heap is used by one thread at a time. Sharing one between threads is a race the runtime
  doesn't check.
- Bulk results go through shared memory: a worker writes into a buffer the spawner gave it, and sends small
  messages such as row numbers.

## 9 Globals

A global is a compile-time constant, so it cannot make an arena or allocate. The arena is made in `main`, and
a global that holds memory starts empty and is filled from there:

```
#unsafe let mut log: Array[Str] = []

#alloc fn main() {
    let mut startup_arena = #alloc mem::Arena.create(1 * mem::MB, name = "startup")
    let mut startup       = mut startup_arena.allocator()
    #unsafe mut log.push(&mut startup, "hello")
}
```

An `#unsafe let mut` global that holds memory takes its values from a heap, or from an arena that is never
freed. The debug check traps anything else.

## 10 FFI

An `extern` that may allocate is marked `#alloc`: it may call malloc, or grow the process's memory in any
other way. An extern without the mark promises it doesn't. There is no `#noalloc`, in FFI or anywhere else.
The compiler can't check C, so it trusts the mark and its absence.

```
#link("SDL_CreateWindow") #alloc extern fn create_window(title: *u8, width: i32, height: i32, flags: u32) -> *u8
#link("SDL_GetTicks") extern fn get_ticks() -> u64
```

An unmarked extern counts as not allocating, so the existing bindings need an audit. Vendor holds about 2,300
externs (gl 663, sdl3 695, raylib 607, sdl 27), and std holds about 200. Each one that may malloc gets
`#alloc`, and `vendor/gl/gen.py` marks the ones it generates.

These C calls in std and the examples allocate after setup:

| Where | What | State |
|---|---|---|
| `std/c/tls.c` | one malloc per root set (`Anchors`) and per identity (`Identity`), at load | accepted for now (known limit in `std/tls.pmr`): a connection's `Tls` state is the caller's memory (`mem::alloc` in `std/tls.pmr`) |
| `std/c/net.c` | `getaddrinfo` per dial, listen and resolve | accepted for now (known limit in `std/net.pmr`): `net::Conn.dial` and `http::Response.send` are not `#alloc`; `net::Address.resolve` once and `http::Response.send_to` avoid it |
| `std/process_unix.pmr` | `posix_spawn` file actions grow a malloc'd list | done: `std/c/process.c` starts with vfork and execve, and `output` polls both pipes |
| `std/process_windows.pmr` | `CreateProcessW` uses the process heap | accepted: it frees it before returning |
| `rt/rt.c` | `pthread_create` | `spawn` is `#alloc` anyway |
| `rt/rt.c`, for native `std/fetch` | `calloc` and `realloc` for a copy of each open request: method, URL, headers and body | accepted for now: `fetch::Request.send` is not `#alloc`; `fetch::finish` and `fetch::abort` free the copy |
| `src/*.c`, through `tools/pomarc` | the compiler front end, malloc throughout | give the C side an arena |
| `examples/30_mini_minecraft.pmr` | `glBufferData` on each chunk rebuild | make the GPU buffers at setup, update them with `glBufferSubData` |

## 11 The programmer's job

- Choosing which allocator each call gets, and whether a function takes one allocator or two.
- Keeping an arena or a heap where it is, and alive, while an Allocator made from it is in use.
- Passing a container's own allocator to its `ensure_cap` and `free`. `IsOwner` checks it.
- Freeing what a container's elements hold before the container: there is no deep free.
- Not keeping a pointer into an arena past its `free_all`, or past a `temp_end` below it.
- Not keeping a pointer into a container's buffer past an `ensure_cap` or a `push` that moves it.
- Keeping the memory a channel message points at alive until the receiver is done with it.
- Using each arena and heap from one thread at a time.
- Sizing the arenas and heaps.

These allocator lifetimes are the caller’s responsibility. For recorded pointers the native debug check below
reports the bad access and the line that stored the pointer.

## 12 What the runtime keeps

`rt/memory.h` keeps only what pomar can't do itself:

- reserving address space and committing pages (`rt_memory_range`, `rt_memory_commit`);
- the list of reserved ranges, which the debug pointer checks and the "is full" messages look up;
- the Allocator calls that compiled containers make (`rt_alloc_in`, `rt_resize_in`, `rt_free_in`);
- zeroing and moving bytes, and the fault traps.

Each range starts with a `mem::Usage` record (cap, used, peak, allocations, reach, limit, first over-cap location,
and reset count), which `print_usage`, `web::Frame()` and the exit report read. An arena's and a heap's first field points at it, so the runtime can name a full one.

## 13 Sizing: soft caps and the report at exit

Choose caps for the largest inputs and concurrent work the program supports. A short session measures only
the paths it exercised. On native targets pages ordinarily become resident on first touch. Ranges whose full
reservation fits a 4 GB slot share the same slot size, so a smaller cap within that size class saves no
address space. With `commit_now = true` setup touches every page of the cap. On wasm, ranges share linear memory.

A native debug build reserves up to `mem::SOFT_CAP` (4) times the declared cap, adding at most 48 GB.
The first allocation past the declared cap prints a warning with the range name and the file and line where
a release build would fail. Allocation can continue up to the debug limit. Release, `pomar test` and wasm
builds enforce the declared cap. Use a hard-cap build to exercise code that handles a full allocator.

On return from main or an explicit exit, a native debug build reports only ranges whose **reach is at
least 80% of cap**, or heaps whose **reach is at least 25% above peak**. A healthy exit is silent.
Set `POMAR_MEMREPORT` when running the executable to choose the detail on stderr.

| Setting | Exit report |
|---|---|
| Unset | Only the ranges that cross either threshold above |
| `1` | All ranges that allocated during this run, with temp scopes and totals |
| `all` | The same report including ranges with zero allocations |
| `0` | Suppress the exit report. The first over-cap warning still appears at the allocating line. |

`--flag memreport` selects the active view as the build default. `--flag no_memreport` selects silence.
A recognized environment setting takes precedence over either flag. A panic skips the exit report.

This example shows the active view from `POMAR_MEMREPORT=1 ./editor`.

```
memory at exit (debug)
  name       kind       cap     peak  %cap  resident     used   allocs  resets  notes
  frame      arena    64 KB    78 KB  122%     80 KB      0 B        5       6  over its cap from game.pmr:11, where --release fails, suggested >= 112 KB
  table      arena    64 KB    16 KB   24%     16 KB    16 KB        1       0
  documents  heap      1 MB   155 KB   20%    208 KB   155 KB      150       0  reach 208 KB (34% over peak from holes)
  1 range without allocations this run omitted (POMAR_MEMREPORT=all to show)
total: 320 KB resident, 3 active / 4 ranges, 156 allocations
```

- **Peak** is the most bytes in use at once. **%cap** uses reach, the furthest byte handed out.
  For arenas, peak equals reach. For heaps, the peak includes block headers and the reach also covers
  holes between blocks. When the two differ, the notes give the heap's reach.
- **Used** is the arena's final offset or the size of the heap blocks still allocated at exit.
  **Resets** counts `free_all` calls, including calls through the Allocator and resets of an empty range.
  Individual frees and temp rewinds affect use without counting as resets.
- **Resident** measures the pages resident at exit, including allocator headers and pages touched by
  `commit_now`. The total includes omitted ranges. Windows shows `-` for this column. If a measurement is
  unavailable, the total says so.
- **Suggested >=** appears only on a tight or exceeded cap. It allows a quarter above the observed reach
  and rounds up to a larger cap. Allow additional room for the largest supported workload.
- Under each active arena, temp scopes form a tree by `temp_begin` line and enclosing scope. Each line
  gives the number of completed runs, the maximum bytes held including nested scopes, and any `temp_keep` count.

  ```
    temp at main.pmr:131    1000 times, up to 71 KB
      temp at hud.pmr:40    1000 times, up to 22 KB
    temp at load.pmr:12     1 time, up to 9 KB, kept 1 time
    and 3 temp scopes under 5% of the peak
  ```

  Scopes under 5% of the arena's peak are collapsed. The runtime can record 4096 distinct scopes and
  reports how many runs exceeded that capacity.

## Debug checks: who still points here when memory dies

Debug builds check when memory dies, not when a pointer is stored. This needs no ranks and no declarations.

1. **Record the store.** At these stores: `set` through a pointer, a field, an index or a global, a `let` or
   `set` of a local that holds a pointer or a slice, and `push`, `insert_at`, `put`, `replace`, `mem::write`, the compiler calls `rt_record_pointer_store` for each pointer
   in the stored value that points into an arena or a heap. The record (40 bytes) holds the place's address,
   the stored pointer and the store's file and line, as an id. It is linked into two lists: the pointed-to
   memory's and the place's. A second store to the same place reuses its record. The records live in a
   reserved range that commits as it fills.
   - **Threads.** Each thread keeps its records in a pool of its own, behind the pool's lock, so a store
     takes no lock another thread is using. A death scans every pool.
   - **Locals.** A thread's records of its own locals are forgotten once their frame is gone: a store
     sweeps those below the stack pointer when they have doubled since the last sweep, and a thread's
     end forgets all of its own. A store into a local of another thread is kept in that thread's pool, so
     it is forgotten with that thread too, before its stack goes.
2. **Scan at death.** An arena's `free_all` and `temp_end`, and a heap's free and moving resize, call
   `mem::release_bytes`, which walks the dying memory's list. An Array, String or Map in an arena that grows
   and moves, or is freed, lets its old bytes die the same way, though the arena does not reuse them. For each place that is still alive and still
   holds a pointer into the dying bytes, the runtime writes a trap address over that pointer. A place is dead
   when it is in the dying memory, or when it is on the stack of the thread that frees, below its stack pointer.
   A local of another thread may be in use: the trap replaces the pointer in one atomic step, and only while
   the place still holds it.
3. **Trap at the use.** Trap addresses lie in a reserved, inaccessible range, in debug builds only. Each
   trapped pointer gets its own window there, so the fault address names its record. The fault handler
   prints all three places. On Linux and macOS it catches the fault on a stack of its own; Windows uses its
   vectored handler.

```
panic: read through a pointer into frame, which was freed or reset at main.pmr:140
  the pointer was stored at game.pmr:88
  at hud.pmr:12 in draw_title
  at main.pmr:131 in run_game
```

- A dangling pointer that nobody reads never fires, so there are no false alarms.
- The name is the arena's or heap's `name`, or "the arena reserved at main.pmr:12" without one.
- **Custom allocators.** The scans run inside the arena's and the heap's code. A custom allocator that passes
  its requests on to them, like the tracker, is checked through them. One that reuses memory by itself,
  without telling its parent, is not checked.
- A pointer that dies when its container grows says so: `read through a pointer into frame, into a container that grew and
  moved at main.pmr:31`.
- Some copies are not recorded: copies into locals that are not a pointer or a slice (a `Str`, an `Array`, a
  struct), parameters, and copies the runtime makes itself, such as Array growth moving elements. For those,
  debug builds still fill dead memory with 0xDD.
- wasm can't catch a memory fault, so it keeps the 0xDD fill only.
- Release builds record nothing, scan nothing and trap nothing.

## Tracing: --memtrace

`pomar build app.pmr --memtrace` (also `run` and `test`) makes a program that records every allocation, resize,
free, arena reset and temp scope, with the call chain of each, into a log file. The source is not touched.
A tool can read the log live, as it grows, or after the run.

- **Mechanism.** `std/build.pmr` has `build::MEMTRACE`. The arena's and the heap's code in `std/mem.pmr` and
  `std/heap.pmr` call `rt_memtrace_event` under `if build::MEMTRACE`, so other builds have no trace of it.
  The flag turns the stack trace on: the recorder walks the frame pointers and names each frame like a panic
  does. It works in release builds too, and records nothing on wasm.
- **The file.** `POMAR_MEMTRACE=path` names it; else it is `<program name>.memtrace` in the working directory.
  The recorder opens it before any global initializer runs and closes it when the program returns, exits or
  panics. A cut log (a crash) is still readable up to its last record. Records are flushed every 100 ms
  (when an event arrives after that), so a viewer sees them with a small delay.
- **Cost.** One frame walk, a table lookup and a 48-byte record per event, under one lock. A call chain is
  written once and referred to by id; a file name or function name is written once. Debug builds also record,
  at the end, the pointers they track (see above), so a viewer can show which memory points into which.
  The tables are reserved address space, not memory, and nothing is allocated from an arena or the heap.
- **Limits.** A chain keeps its 64 innermost frames (the event is flagged). Inlining by `--release` merges
  frames, as it does in a panic's chain.
- **The exit scan.** When `main` returns, when the program exits, or when it panics, the recorder reads every
  aligned word of the globals, the stack, each arena's bytes in use and each heap's reach. A word that holds an
  address inside a heap's handed-out bytes becomes an EDGE. A viewer marks from the roots (the globals, the
  stack and the arenas) through the heap blocks it reaches. A live heap block it never reaches is a leak: nothing
  can free it any more.
  - It is conservative, like a conservative collector. A word that only looks like a pointer keeps its block,
    so a leak can go unseen, but a block that is still held is never called a leak.
  - `main` calls the scan before it returns, while its locals exist. Programs often keep their state in a function
    `main` calls, such as `app::run`, whose frame is gone by then. So the scan also reads the dead stack below
    `main`, down to the deepest point an allocation reached, and runs 1 MB lower to leave those frames intact.
  - Only the thread that ends the program is scanned. A panic scans no stack, since it may run on the fault
    handler's own stack; the record says so.
  - Memory that C code got with malloc is not scanned: a block held only from there reads as a leak.

### Format

All numbers are little endian, version 1. The file starts with a 64-byte header:

```
u8  magic[8]   = "PMRMTR01"
u32 version    = 1
u32 head_size  = 64
i64 start_ns   monotonic clock at init (events are relative to it)
i64 wall_ns    unix time in ns at init (0 if unknown)
i64 pid
u32 ptr_bits   64
u32 reserved
u8  pad[16]    zero
```

Then records. Each is an 8-byte head `u8 kind; u8 flags; u16 thread; u32 len`, then `len` payload bytes; `len` is
a multiple of 8 (the payload is padded with zeros). A reader skips a kind it does not know by `len`.

| kind | name         | payload |
|---|---|---|
| 1 | EXE          | path of the program (utf8, no NUL) |
| 2 | STRING       | `u32 sid; u32 byte_len;` then the bytes |
| 3 | MEMORY       | `u32 id; u32 memkind (1 arena, 2 heap); i64 cap; i64 t; u32 name_sid; u32 file_sid; i64 line` |
| 4 | FRAME        | `u64 addr; u32 file_sid; u32 line; u32 func_sid; u32 func_file_sid` |
| 5 | STACK        | `u32 stack_id; u32 depth;` then `u64 addr[depth]`, innermost first |
| 6 | EVENT        | `i64 t; u32 memory_id; u32 stack_id; u64 addr; u64 old_addr; i64 size; u32 file_sid; u32 line`; head.flags is the event kind, ORed with 0x80 when the chain was cut |
| 7 | STORES_BEGIN | `i64 t; u32 count; u32 pad` |
| 8 | STORE        | `u32 from_memory_id; u32 to_memory_id; u64 place; u64 value; u32 file_sid; u32 line` |
| 9 | END          | `i64 t; i64 exit_kind` (0 return, 1 exit, 2 panic) |
| 10 | SCAN        | `i64 t; u32 when (0 main returned, 1 exit, 2 panic); u32 stack (1 when the stack was scanned)` |
| 11 | EDGE        | `u64 place; u64 value; u32 from_memory_id; u32 to_memory_id`; head.flags is where `place` is: 0 in the memory `from_memory_id`, 1 in the globals, 2 on the stack (then `from_memory_id` is `0xFFFFFFFF`) |

- A string's id (`sid`) starts at 1; 0 is the empty string and has no record. Stack ids and memory ids start at 0.
  A STRING, FRAME or STACK record comes before the first record that uses it.
- `t` is nanoseconds since `start_ns`. `thread` is a small id, 1 for the main thread.
- A MEMORY's id is its index in the runtime's list of ranges. Its `cap` is the arena's or heap's own cap.
  A range is never destroyed, so the id is stable.
- A FRAME is a code address (the return address minus 1) with the file and line of its call, and the function
  that holds it and that function's file. A frame in the C runtime has the symbol name and no file or line.
  The file is spelled as the compiler read it: std files carry the compiler's std directory.
- An EVENT's `file_sid` and `line` are the allocating line: the `loc` the std handler received.
- SCAN and its EDGEs come once, at the end, before STORES and END. `to_memory_id` is always a heap and `value`
  lies in its reach; whether a heap block holds `place` is the viewer's to find from the events.
- STORES come only from debug builds, written once at the end: one STORE per pointer into an arena or a heap that
  is still recorded. `from_memory_id` is `0xFFFFFFFF` when the place is in no range (a global or the stack).

Event kinds (`flags & 0x7F`):

| kind | name       | addr, old_addr, size |
|---|---|---|
| 1 | ALLOC      | addr is the result (0 when the allocator was full), size the bytes asked |
| 2 | RESIZE     | addr is the result (0 when full), old_addr the block resized, size the new size. The only event for a resize: no FREE of old_addr and no ALLOC of addr follow |
| 3 | FREE       | addr is the block; size its requested size on a heap, 0 on an arena (an arena ignores frees) |
| 4 | FREE_ALL   | size is the bytes that were in use |
| 5 | TEMP_BEGIN | size is the arena offset at the mark |
| 6 | TEMP_END   | size is the bytes released |
| 7 | TEMP_KEEP  | size is the bytes kept |

An ALLOC or RESIZE that found no room is recorded before the caller panics, so a failed allocation is in the log.
Events with no address (FREE_ALL and the temp scopes) have addr and old_addr 0.
