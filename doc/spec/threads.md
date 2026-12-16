# Threads

Threads run named functions and channels carry bit copies. An argument states all shared memory explicitly.

## 1. Setup, spawn and join

`#alloc thread::spawn(f, argument)` creates a thread with a 64 MiB stack. Its caller must be `#alloc`. The callback is a plain `*fn(A) -> R`: workers cannot create arenas or heaps. Make the workers' arenas at setup and pass them, or their pointers, through the argument.

An `own thread::Thread[R]` must end with `thread::join(own worker)` on every path. Join waits and returns the result as a bit copy. It does not copy pointed-to buffers or allocate memory. A result therefore belongs to an allocator supplied by the spawner.

`thread::detach(own worker)` ends the `own` instead, for a worker nobody waits for: one that runs until the program exits, or one stuck in a call that cannot be cancelled. Its slot and record go back when it ends. Its result is dropped, so `R` cannot be own, and its argument cannot point into the caller's frame.

## 2. Shared memory

A worker has no implicit arena. Give each worker an arena or heap used by that worker alone. An allocator is not synchronized: two simultaneous users race. Shared output buffers are useful for bulk work: each worker writes disjoint rows, then sends a row number through a channel.

Keep an argument's and result's memory alive until all users finish. A thread holding a pointer into a local stack frame must be joined in the function that owns the local. Stack-pointer escape checks remain in force. Freeing arenas and heap blocks is the programmer's responsibility; debug lifetime checks can diagnose recorded stale pointers.

## 3. Arenas and results

```
struct Job { arena: *mut mem::Arena, output: []mut u8 }

fn worker(job: *mut Job) -> int {
    let mut allocator = mut job.arena.allocator()
    let own before = mut job.arena.temp_begin()
    let text = fmt(&mut allocator, "working")
    println(text)
    mem::temp_end(own before)
    return 1
}
```

Neither spawn nor join creates a hidden arena, relocates a result or changes a pointer's allocator. The spawner chooses when a worker's arena can be freed. Results that survive a `free_all` must be written into another supplied arena, heap or shared buffer.

## 4. Channels

`Channel[T].make(mut allocator, cap)` allocates a fixed number of slots from its allocator. The channel is a handle; copies refer to the same queue. There is no `bytes` parameter or byte ring.

```
let channel = thread::Channel[int].make(mut allocator, 64)
channel.send(7)                     // waits while full
let item = channel.recv()           // ?int; waits while empty and open
let ready = channel.try_recv()      // ?int; never waits
channel.close()
for item in channel { println(item) }
```

Send and receive copy only the message's bits. A `Str`, `Array` or pointer continues to refer to its original memory. Neither operation takes an allocator. Keep that memory alive until the receiver finishes, and do not reuse or mutate it concurrently without synchronization.

Send on a closed channel and closing twice panic. Receive returns none when closed and empty. A full channel blocks until a slot is available; it never grows.

### Own messages

`T` may be own: an own struct, or a result that holds one, `Channel[own Conn | DbError]`. A message then has one owner at every moment. `send` takes it over (`channel.send(own conn)`, `channel.send(connect(id))`), and what `recv`, `try_recv` and `for message in channel` give must be consumed like any own value.

Such a channel is own itself, as an `Array[own File]` is, because messages can wait in it. It is not copied: one binding holds it and threads share it through a `*thread::Channel[T]` in their argument. Every function of a channel takes that pointer, and a channel value is passed as one without a mark, so plain channels read as before.

```
let own results = thread::Channel[own Conn | DbError].make(mut allocator, 8)
let own worker = #alloc thread::spawn(connect_all, Job(results = &results))
...
results.close()
for result in consume(own results) { keep(own result) }
```

`for message in consume(own channel)` ends the channel: it hands over every message until the channel is closed and empty, and waits while it is open, so close it first or from another thread. Like the other consuming loops its body cannot `break` or `return`. The plain `for message in channel` may stop early, since the channel still owns what is left. A struct with such a channel in a field is an own struct.

## 5. Atomics

A number or flag that several threads change is a `thread::AtomicInt` or a `thread::AtomicBool`. Every operation on one is a whole step that no other thread can split.

```
let STOP = thread::AtomicBool(false)        // a global: no mut, no #unsafe

struct Job { done: *thread::AtomicInt }     // or shared by a read-only pointer

fn work(job: Job) -> int {
    while not STOP.load() { job.done.add(1) }
    return 0
}
```

| call | does |
|------|------|
| `a.load()` | the value |
| `a.store(v)` | sets it |
| `a.swap(v)` | sets it and gives the value it replaced |
| `a.compare_exchange(expected, v)` | sets it only while it still holds `expected`; true when it did |
| `n.add(amount)` | `AtomicInt` only: adds, and gives the value before |

The value is private, so there is no plain read or write to mix with these. `AtomicInt`, `AtomicBool`, `Mutex`, `Condvar` and `WaitGroup` change through read-only pointers (and embed `NoCopy` so they cannot be copied by value—share them by pointer or as globals), as `Channel[T]` changes its queue through a shared handle. These six synchronized types in `std/thread` are the exceptions to the mutation invariant (mutation chapter, section 6). All atomic operations are sequentially consistent; there are no weaker orderings to choose.

`thread::Mutex` acquires with `let own guard = mutex.lock()` and releases with `thread::unlock(own guard)` (linear `own Guard` enforces unlocking on every path). `thread::Condvar` waits under a guard (`condition.wait(&guard)`) and wakes via `notify_one()` or `notify_all()`. `thread::WaitGroup` counts tasks with `add(n)`, `done()` and `wait()`.

`thread::atomic_load`, `atomic_store` and `atomic_add` do the same on a plain `int` behind a pointer, for an int that lives in memory someone else lays out, such as an Array element.

## 6. Output and panics

Output calls from different threads serialize whole calls. `std/log` formats each line in a fixed 4 KiB buffer before writing, truncating longer lines. A panic ends the program and prints the current thread's call chain.

## 7. wasm32

The wasm target runs workers synchronously and join returns their saved result. The same explicit allocator and bit-copy rules apply. Atomics are plain reads and writes there. A channel operation that would wait panics with a deadlock diagnostic because no other thread can run.
