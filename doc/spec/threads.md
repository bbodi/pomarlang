# Threads

Threads are fork and join on named functions, plus channels that carry copies. There are no
closures, so a thread shares exactly what its argument says. Both types are builtins of
`std/thread`, declared there with `#builtin` like `Pool`.

```
import "std/thread"

struct Row { y: int, pixels: Array(u8) }
struct Work { jobs: thread::Channel(int), rows: thread::Channel(Row) }

fn worker(w: Work) -> int {
    let mut n = 0
    for y in w.jobs {                                 // until the channel is closed and empty
        w.rows.send(Row(y = y, pixels = render(y)))   // the channel takes a copy
        set n += 1
    }
    return n
}

fn main() {
    let jobs = thread::Channel(int).make(36)
    let rows = thread::Channel(Row).make(36, bytes = 36 * 96)
    for y in 0..36 { jobs.send(y) }
    jobs.close()
    let own ts = Array(own thread::Thread(int)).with_cap(8)
    for i in 0..8 { push(&mut ts, own thread::spawn(worker, Work(jobs = jobs, rows = rows))) }
    for k in 0..36 { let r = rows.recv() orelse panic("short") ... }
    for t in free(own ts) { thread::join(own t) }
}
```

## 1. Spawn and join

`thread::spawn(f, arg)` runs `f(arg)` on a new thread and gives an `own Thread(R)`, where `R` is what
`f` returns. `f` is a `*fn` with one parameter (functions chapter, section 9): a function's name,
or any value of such a type, a local or a field. So it is a plain function: not an `extern`, not
inline (no `#block` parameter), not generic, not `#unsafe`. `arg` is checked as the argument of a
call through `f`, with the same marks and messages: `own x` for an own parameter, `&mut x` for a
`*mut` one.

`thread::join(own t)` waits for the thread and gives `f`'s result.

A `Thread(R)` is own: it must be joined, and the checker says so as for any own value
(`t not consumed at end of scope`, with `thread::join(own ...)` as the way to consume it).
`#unsafe forget(own t)` leaks the thread and never waits for it.

At most 63 threads run at once. One more panics: `too many threads: 63 are running, join one first`.

## 2. What a thread may point at

The argument is copied into the thread as it is, so a thread may read and write memory of the
caller through pointers in it. That memory outlives the thread by two rules that already exist:

- A `Thread` holds memory, so it cannot leave the `arena` block it was spawned in (memory
  chapter, section 3). The thread is joined before that arena ends.
- A `Thread` counts as holding a pointer, so one spawned with a pointer into the caller's stack
  frame carries the stack taint (memory chapter, section 6). It cannot be returned, stored through
  a pointer or pushed into a container: it is joined in the function that spawned it.

To hand several threads pointers, put the shared state in arena memory (`Array(T).with_len(n)`,
then `&mut a[i]`) rather than in locals, so the threads can sit in an `Array(own Thread(R))`.

A by-value parameter is read-only through every depth (mutation chapter, section 2), so a thread
that writes through its argument declares it `own` and is spawned with `own`:
`fn render(own b: Band)`, `thread::spawn(render, own Band(y0 = y, px = &mut img))`. Taking it as
`*mut T` works too: `thread::spawn(fill, &mut slots[i])`.

Two threads writing the same memory at the same time is a race the checker does not see. A global
two threads write is `#unsafe let mut`, and each write to it is marked `#unsafe`; otherwise threads
share memory only through what spawn hands them. `thread::atomic_add`, `atomic_load` and
`atomic_store` work on an `int` that several threads touch.

## 3. Arenas and the result

A thread starts with an arena of its own and allocates there, and its `arena { }` blocks nest
inside it. The thread's arena lives until `join`. `join` moves the result out of it into the
caller's current arena, then frees it. So `R` may hold memory: a `String`, an `Array`, a struct of
them, an own value.

What moves is what lives in the thread's arena: a `Str`, `String`, `Array`, `Map` or `Pool` whose
buffer is there is copied, with what its elements hold. A buffer elsewhere (a literal, the caller's
memory, C memory) stays where it is. A raw `*T` is kept as it is, and one that points into the
thread's arena panics at `join`: `the thread's result points into the thread's own arena, which
ends at join`.

In a debug build, storing the thread's own memory into memory of the caller, or into a global,
panics where it happens: `value from a thread's arena stored outside it: the arena ends with the
thread` (the depth check, memory chapter section 6). Memory of the caller stored into the thread's
is older, and passes.

## 4. Channels

`Channel(T)` is a queue of messages with room for a fixed number of them. It is a handle: copies
of it are the same channel. It lives in the arena it was made in, so it cannot leave that arena
block, and every thread that uses it is joined inside it.

```
let ch = thread::Channel(Row).make(64, bytes = 8192)   // or thread::make(64) where the type is known
ch.send(row)                // a copy; waits while the channel is full
ch.recv()                   // ?Row: waits while it is empty; none once closed and empty
ch.try_recv()               // ?Row: none when there is nothing right now
ch.close()                  // no more sends
ch.len()                    // messages waiting
for r in ch { }             // recv until closed and empty
```

`T` must be plain: a message is copied, and an own value would be duplicated. `send` copies the
message into the channel, and what it holds memory for goes into the channel's byte ring, `bytes`
long. `recv` copies the message out into the receiver's current arena. A message that holds no
memory is one copy of its bytes and needs no ring. When `T` holds a `Str`, `String`, `Array`,
`Map` or `Pool`, the call must give `bytes`, which is the room for what the queued messages hold,
capacities included, each rounded up to 16 bytes.

Which buffers are copied follows section 3: those in the sending thread's arena. A buffer
elsewhere stays shared, a literal for instance. A `*T` in a message is kept. When it points into
the sender's arena, that memory must live as long as the channel does, or the send panics.

`send` waits while all `cap` slots are taken or the ring has no room for the message. A message
that alone needs more than `bytes` can never be sent and panics. `send` on a closed channel and a
second `close` panic.

`each` exists only as a `for` loop's source.

## 5. Output and panics

`print`, `println` and `eprintln` from different threads interleave line by line, never inside one
call. A panic in any thread ends the program with exit code 101, printing that thread's call chain,
which ends at the thread's function. Other threads stop where they are.

## 6. wasm32

Under `--target wasm` there is one thread. `spawn` runs the function to its end before it returns,
inside an arena block of its own, and moves the result out as `join` would; `join` only hands it
over. `cpu_count()` is 1. A channel operation that would wait (a `send` on a full channel, a
`recv` on an empty open one) panics with `deadlock: ... no other thread can run`. A program that
queues all its work and closes the job channel before it spawns, with result channels big enough,
runs the same on both targets: `examples/23_mandelbrot_threads.pmr` is one.

## 7. Errors

| Message                                                                 | Section |
|-------------------------------------------------------------------------|---------|
| `spawn runs a *fn with one parameter, not int`                          | 1 |
| `spawn passes one argument, the function takes 2`                       | 1 |
| `c_abs is an extern: a C function has no address here`                  | 1 |
| `each_twice is an inline function and has no address`                   | 1 |
| `ident is generic: write a function that calls one instance`            | 1 |
| `raw is unsafe: a call through a pointer could not carry the mark`      | 1 |
| `too many threads: 63 are running, join one first` (runtime)            | 1 |
| `this points into a local variable, which ends with the function`       | 2 |
| `the thread's result points into the thread's own arena, which ends at join` (runtime) | 3 |
| `value from a thread's arena stored outside it: the arena ends with the thread` (debug) | 3 |
| `Channel(own File) cannot carry own values: a message is copied`        | 4 |
| `Channel(Msg) holds memory: give the channel room for what its messages hold, make(cap, bytes = n)` | 4 |
| `the message needs 30 bytes, the channel has room for 16: make it with more bytes` (runtime) | 4 |
| `the message points into the sender's arena, which can end before it is received` (runtime) | 4 |
| `send on a closed channel`, `close of a closed channel` (runtime)       | 4 |
| `a channel needs room for at least one message` (runtime)               | 4 |
| `deadlock: the channel is full and no other thread can run` (wasm)      | 6 |

## 8. Implementation

- **Image.** The native image is one reservation of 64 slots of 32 arena regions each. Slot 0 is
  main's, and each running thread owns another. An address still gives its region with one
  subtraction and a shift; the slot is the region divided by 32, and the depth what is left over.
  The runtime tries smaller regions and fewer slots when the system refuses the big reservation.
- **Per-thread state.** The arena stack, the output buffer and the unwinder's stop frame are
  thread-local. While any thread runs, a print call collects its text in a thread-local buffer
  and appends it to stdout under a lock when it ends.
- **Spawn.** gen allocates a record in the current arena: 64 bytes for the runtime, the `*fn`,
  the argument, room for the result. It stores the pointer and the argument and calls `rt_spawn`
  with the address of the thread entry for the `*fn` type. That entry (`pt_fn<type>`, one per
  `*fn` type the checker saw spawned, written by the first gen worker) reads both from the record,
  calls through the pointer with the normal calling convention, and stores the result back.
  Threads get 64 MB stacks.
- **Moving values.** `copy`'s type tables drive the moves, with one more node kind for a raw
  pointer so it can be checked. A move copies only buffers inside a given address range: the
  thread's slot for `join` and `send`, the channel's ring for `recv`. A sizing pass first counts
  the bytes a `send` needs, so the message takes one contiguous span of the ring, and spans are
  freed in the order they were taken.
- **Channels.** A channel is a mutex, two condition variables, the slots and the ring, all in the
  arena it was made in.
