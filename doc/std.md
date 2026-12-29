# The standard library and vendor, module by module

What each module is for and how to use it. This is the part `pomar api std/x` cannot show: which results are
slices of the input, what allocates, and the shapes to follow. The signatures and the `panics:` lines are in
the doc comments: `pomar api std/os` lists a module, `pomar api std/os read_file` shows one name.
doc/guide.md describes the language itself; the chapters named here are its sections.
[doc/defaults.md](defaults.md) lists the defaults and trust boundaries: hashing, memory, overflow, TLS, wasm.


## Declared hooks

`pomar api std/op` lists the arithmetic, comparison, hashing, indexing and iteration hooks.
Use `#impl(op::name)` to attach one to a function. The `op::` and `core::` qualifiers are in
the prelude. Implement `core::fmt` for custom printing, `iterator::iter` to supply an iterator,
and `json::to_json` or `json::from_json` for custom JSON. Import `std/iterator` or `std/json`
to name their declarations.

## Allocation conventions

Every function that allocates takes `allocator: *mut mem::Allocator`.

- Constructors and free functions take it first.
- Methods on a value or a mutable resource take the receiver first and `allocator` second, so the dot-call works.
- Pass the Allocator of an arena or a heap. Make it once with `mut frame_arena.allocator()` and keep it in a
  local: `&mut frame`, or `mut allocator` when a pointer is wanted.
- The `cost:` comment of a function describes the result and any scratch it leaves in that allocator.
  Scratch in an arena ends at `free_all`. Scratch in a heap needs an explicit free.

`mem::Arena.create(cap, commit_now = false, name = "")` and `heap::Heap.create(cap, ...)` are setup operations
marked `#alloc`. Both are pomar code (std/mem.pmr, std/heap.pmr).

- `free_all`, `temp_begin` and `temp_end` take the arena itself. `usage()` gives its cap, use, peak, reach,
  allocation count and `free_all` count.
- `free_all(release = true)`, on an arena or a heap, also gives every page past the first back to the OS and keeps the
  cap and the counts. Leave it out in a cycle: reused pages would fault in again. On wasm it only frees.
- `mem::print_usage()` prints the cap, peak and resident bytes of every arena and heap. Resident bytes are the
  pages written to: a cap is address space, not memory.
- Native debug builds report tight or fragmented ranges at exit. Run with `POMAR_MEMREPORT=1` for
  active ranges and temp scopes, `all` for every range, or `0` to silence the exit report.
- `xs.free(mut allocator)` gives back the one buffer of an Array, a String or a Str, or the tables of a Map.
  There is no deep free. An arena reuses nothing; in a debug build the freed bytes of an Array or a Map die
  there, so a pointer kept into them traps. An Array or Map of own values frees in the loop form,
  which hands every element out first: `for x in free(own xs, mut allocator) { close(own x) }`.
- `mut xs.push(mut allocator, x)`, `mut s.push(mut allocator, b)`, `mut s.push_str(mut allocator, text)` and
  `mut m.put(mut allocator, k, v)` grow a full Array, String or Map first, to twice its capacity (at least 8,
  or 16 for a String). If the buffer is the last allocation of an arena it grows in place. Anywhere else the
  old buffer stays behind in the allocator.
- `put` gives nothing. `mut m.fetch_put(mut allocator, k, v)` stores the same way and returns the value it replaced,
  a `?V`. A Map of own values takes only `fetch_put`: the replaced value must be consumed.
- `try_push`, `try_push_str`, `try_insert_at`, `try_insert_str` and `try_put` never allocate and give false when the container
  is full. They take plain elements and values only: an `own` element has no `try_` form, so use `push` or `fetch_put`.
- A Map's `set m[k] = v` panics when a new key finds the Map full.

To find who allocates what and how long it lives, build with `--memtrace`. The program then writes every
allocation, resize, free, reset and temp scope, each with its call chain, to a binary log: `<program>.memtrace`
in the working directory, or the path in `POMAR_MEMTRACE`. doc/spec/memory.md, "Tracing: --memtrace", gives the
record layout, so a script can read it.

- `split`, `lines` and `split_whitespace` are block iterators. Their `_collect` forms take an allocator and
  retain the result.
- `m.keys()`, `m.values()` and `xs.iter()` are iterators (std/iterator). `for` runs them, and
  `into_array(mut allocator)` retains the result.
- `os::args()` reads the startup arguments without an allocator.
- Functions whose result size depends on the input, such as file reads and JSON parsing, use checked allocation
  and return an error when it fails.
- A full fixed container still panics. Use its `try_` operation when failure is expected.

- `thread::spawn` is `#alloc`. A channel's make function takes an allocator, while send, recv and join only
  copy bits. `thread::detach` lets a thread nobody joins run on; its slot and record go back when it ends.
- HTTP handlers receive a request allocator.
- `web::run` takes the frame arena (`*mut mem::Arena`), passes its Allocator to the frame callback and frees
  the arena after each frame.
- TUI buffers are allocated at setup, for a maximum screen size.
- Log functions accept `#text` and use fixed line buffers.

## vendor: C bindings

Bindings to C libraries live beside std, in `vendor/`.

- `vendor/sdl3`: SDL3. `Window` is a window with a 2D renderer, `GlWindow` one with an OpenGL 3.3+ core context
  and the keyboard and mouse state of its last `poll`, and `AudioOut` a mono f32 playback stream.
- `vendor/gl`: OpenGL 1.0-4.6 core, loaded on the first call. It adds `program(vs, fs)`, buffers, textures, an
  offscreen `target`, `read_rgb` for headless frames, and `has_context()`, which checks for a current context
  without failing when no OpenGL library is installed.
- Also `vendor/raylib` (plus `vendor/raylib/raymath`) and
  `vendor/stb/{image,image_write,truetype,rect_pack,vorbis}`.

Raw calls keep the C name without its prefix, in snake_case: `glDrawArrays` is `gl::draw_arrays`. Each module
adds a few safe helpers on top. `examples/vendor/` has one example per library.

Under `--target wasm`, `vendor/gl` draws with WebGL2 on the page's canvas. The calls WebGL2 has (GLES 3.0,
listed in `vendor/gl/loader.c`) are imports served by `rt/wasm/webgl.mjs`, so GL code runs unchanged as long as
it stays inside them.

- Names are small integers, as in GL.
- `#version 330 core` shaders are rewritten to `#version 300 es` with `highp` precision.
- `program`, `target` and `read_rgb` work, `version_at_least` sees 3.0, and `has_context()` reports whether
  the canvas has a non-lost WebGL2 context.
- Every other call (compute, direct state access, `polygon_mode`, buffer mapping, `debug_output`) stops the
  program with a message such as `not available in WebGL2: glDispatchCompute`.
- GLSL that ES rejects, such as an implicit int to float, comes back as `ShaderFailed`.

`test/webgl.sh` checks this against a fake context under node.

## std/iterator

An `Iter[S, T]` is a cursor `S` that yields `T`. A cursor is a view: a struct that remembers where to look.

- The cursor's module defines `pub #impl(op::each) fn visit(c: *S, body: #block(x: T))` for it.
- The container's module makes the cursor and wraps it with `iterator::Iter.from`.
- `xs.iter()` (an Array, a `[N]T` or a Slice), `m.keys()` and `m.values()` are in the prelude. A type of your own
  adds a cursor in three lines.
- Every `Iter` is a `for` source.
- Adapters store the cursor together with a count or a function pointer. `filter_fn(pred)` and
  `map_fn(transform)` run their functions on demand.
- The terminals `filter_into_array`, `filter_map_into_array`, `fold` and `for_each` accept blocks that can refer
  to local variables.
- `text.lines_iter()` and `text.split_iter(sep)` yield the same slices as the block forms `lines` and `split`.

```
for v in m.values() { }                                  // and for x in xs.iter(), for x in g.cells()
xs.iter().skip(n)  take(n)                               // lazy views
for i, x in it.each_indexed() { }                        // the place in what it yields, from 0: an iterator has no for i, x short form
it.count()  find({ x => ... })  position({ x => ... })  nth(n)  any  all  contains(x)   // ?T, ?int, int, bool
it.into_array(mut allocator)                             // two passes: count, then copy
let sizes: Array[int] = it.map_into_array(mut allocator, { x => x.len() })       // a map is the last step; the let says the type
let rows: Array[Row] = it.map_indexed_into_array(mut allocator, { index, x => Row(place = index, name = x) })  // the same, with the place from 0
let by_name: Map[Str, Row] = it.into_map_by(mut allocator, { row => row.name })  // of two rows with one key the later stays
mut out.extend(mut allocator, xs)  mut out.extend(mut allocator, m.values())  // extend takes anything with an iterator::iter
pub #impl(iterator::iter) fn as_iter(g: *Grid) -> iterator::Iter[Cells, Cell]  // optional: a Grid is then iterable, mut out.extend(mut allocator, g)
struct Cells { g: *Grid }                                // a cursor of your own
pub #impl(op::each) fn visit(c: *Cells, body: #block(cell: Cell)) { ... body(cell) ... }
fn cells(g: *Grid) -> iterator::Iter[Cells, Cell] { return iterator::Iter.from(Cells(g = g)) }
```

`iterator::iter(x) -> Iter[S, T]` declares that `x` is iterable. Arrays (by `[]T`) and every `Iter` have one, and
a type of your own may declare one.

- A function that takes anything iterable declares an `Iter` parameter, `src: iterator::Iter[S, T]`, as
  `extend` does. An argument that is not an `Iter` is passed as its `iterator::iter()`, so `total(xs)` and
  `total(grid)` both work with `fn total[S](src: iterator::Iter[S, int])`.
- A Map has no `iterator::iter`, because whether to iterate its keys or its values is the caller's choice.
- A chain keeps `.iter()`: write `xs.iter().find(...)`, not `xs.find(...)`, because the receiver of a dot-call
  decides which function is found.

A cursor points at its container, so keep the container where it is while the iterator is in use. Elements are
copied out, so iterators suit plain element types only. To modify elements, `for mut p in &mut xs` stays the way
to write it.

## std/thread synchronization

A `thread::Mutex` has a stable address that all its users share.

- `let own guard = mutex.lock()` acquires it, and `thread::unlock(own guard)` releases it.
- Check a condition in a loop while holding the lock.
- `condition.wait(&guard)` releases the mutex while it waits and reacquires it before it returns.
- Signal a change with `notify_one()` or `notify_all()`.

A `thread::WaitGroup` tracks outstanding work.

- Call `group.add(n)` before starting the workers.
- Each worker calls `group.done()` once, when its task is complete.
- Call `group.wait()` before using their results.

## std/base64

`base64::encode(bytes, mut allocator)` gives a `Str` and `base64::decode(text, mut allocator)` gives an
`Array[u8] | base64::InvalidBase64`. The variants take the same arguments. Here is how each writes `[0xfb, 0xff]`.

| RFC 4648 alphabet | With `=` padding | Without padding |
|---|---|---|
| Standard (`+`, `/`) | `encode`, `decode` (`+/8=`) | `encode_raw`, `decode_raw` (`+/8`) |
| URL-safe (`-`, `_`) | `encode_url`, `decode_url` (`-_8=`) | `encode_raw_url`, `decode_raw_url` (`-_8`) |

Each decoder accepts only what its encoder writes. Whitespace, wrong padding and nonzero discarded bits
fail. `InvalidBase64.offset` points to the bad byte or, if the length is invalid, to the end of the input.

## std/enc

`enc::hex_encode(bytes, mut allocator)` gives a lowercase `Str`, two digits per byte. `hex_encode_upper` writes
uppercase. `enc::hex_decode(text, mut allocator)` accepts mixed case and returns `Array[u8] | enc::InvalidHex`.
An odd length gives `offset = text.len()`. Otherwise the offset points to the first non-hex byte.
Whitespace and a `0x` prefix are errors.

```pmr
let mut buf = [4]u8(fill = 0)
let count = enc::hex_encode_into("Hi", &mut buf)
println(Str.from_bytes(buf.slice(0, count)))   // 4869
let written = enc::hex_decode_into("4869", &mut buf) orelse return
println(Str.from_bytes(buf.slice(0, written)))   // Hi
```

The `_into` forms return the byte count without allocating. A short buffer panics on valid input.
On `InvalidHex` the buffer may hold the prefix decoded before the error.

## std/crypto

`crypto::sha256(data)` and `crypto::hmac_sha256(key, data)` return `[32]u8`. Only the hex forms allocate:
`crypto::sha256_hex(mut allocator, data)` and `crypto::hmac_sha256_hex(mut allocator, key, data)` give 64
lowercase digits. To check a message, pass the full 32-byte tag to `crypto::hmac_sha256_verify(key, data, tag)`.
Any other length gives false.

```pmr
let mut digest = crypto::Sha256.new()
mut digest.update("ab")
mut digest.update("c")
assert(crypto::ct_eq(digest.finish(), crypto::sha256("abc")))
```

`crypto::HmacSha256.new(key)` takes the same `update`, `finish` and `finish_hex(mut allocator)` calls.
Both let you keep adding bytes after reading the result.

- `crypto::chacha20_block(key, nonce, counter)` gives 64 keystream bytes for a 32-byte key, a 12-byte
  nonce and a `u32` block counter. `crypto::chacha20_xor(key, nonce, counter, &mut data)` encrypts or
  decrypts in place and panics before writing if the counter would wrap. Use a unique nonce for each
  message under a key ([RFC 8439](https://datatracker.ietf.org/doc/html/rfc8439#section-2.4)).
  ChaCha20 alone provides no authentication.
- `ct_eq` compares bytes and `ct_eq_str` compares text. When the lengths match, they scan every byte.
  The compiler gives no timing guarantee. `crypto::wipe(&mut buf)` writes zeros on a best-effort
  basis. An optimizer may drop the writes, and copies elsewhere remain.

## std/hash

These checksums and hashes allocate nothing.

- `hash::crc32c(data)` uses the Castagnoli polynomial. For gzip's IEEE CRC use `gzip::crc32`. To process chunks, start
  `hash::crc32c_update(crc, chunk)` at zero and pass each result to the next call.
- `hash::fnv1a64(data)` works the same way with `hash::fnv1a64_update(previous, chunk)` starting at
  `hash::FNV1A_OFFSET`.
- `hash::wyhash(data, seed)` uses wyhash 4.2 for trusted keys. `hash::wyhash_u64(value, seed)` hashes the
  eight little-endian bytes of `value` without a buffer.
- `hash::siphash24(data, key0, key1)` and `hash::siphash13(data, key0, key1)` take the two little-endian
  `u64` halves of a secret key. For chunks use `SipHasher.with_key_24` or `SipHasher.with_key_13`.

```pmr
let mut hasher = hash::SipHasher.with_key_24(key0, key1)
mut hasher.write("ab")
mut hasher.write("c")
assert(hasher.finish() == hash::siphash24("abc", key0, key1))
```

## std/gzip

gzip (RFC 1952), zlib (RFC 1950) and raw DEFLATE (RFC 1951), after Go's `compress/gzip`, `compress/zlib` and
`compress/flate`. It is pure pomar, so it works on every target, wasm included.

- `gzip::compress(mut allocator, data, level = gzip::Level.Default)` and `gzip::decompress(mut allocator, bytes)`
  give an `Array[u8] | gzip::GzipError`. `compress_zlib`/`decompress_zlib` and `compress_raw`/`decompress_raw` work
  the same way.
- `Level` is `NoCompression` (stored blocks), `Fast`, `Default` or `Best`. `Fast` and `Default` use LZ77 with fixed
  Huffman codes. `Best` is zlib's level 9: lazy matching, and a dynamic Huffman code per block of 16384 tokens. Its
  output is within about 0.1% of zlib's. Every level falls back to stored blocks when those come out smaller, and
  any inflater reads the output.
- `decompress` reads concatenated members, as Go does. It checks every CRC32, size, header CRC16 and Adler32.
- Decompression allocates with checked allocation. A full allocator gives `MemoryFull`, never a panic, so input from
  the network cannot stop the program.
- `decompress_into(data, &mut dst)`, `decompress_zlib_into` and `decompress_raw_into` inflate into a buffer you
  have, with no allocation, and give the byte count as an `int | gzip::IntoError`. A full `dst` gives
  `OutputFull`, and input that ends inside the stream or its trailer gives `Truncated`. Both carry `written`, the
  bytes of `dst` that hold output, as zlib's `inflate` leaves them.
- `GzipError` is `StreamError | MemoryFull` and `IntoError` is `StreamError | OutputFull`, where `StreamError` is
  `BadHeader | BadStream | Truncated | BadChecksum | BadSize`. Match the error, not its `why` text.
- `gzip::crc32(data)` and `gzip::adler32(data)` are the checksums alone. `crc32_update` and `adler32_update` continue
  a running value.

```
let own w = gzip::Writer.new(mut allocator)
mut w.set_header(gzip::Header(mod_time = 0, os = 3, name = "map.ogz", comment = "", extra = []))
mut w.write(mut allocator, part) orelse err { gzip::discard(own w, mut allocator); return err }
let packed = gzip::finish(own w, mut allocator) orelse return   // the gzip bytes

let mut r = gzip::Reader.open(mut allocator, packed) orelse return
println(r.header().name)                // the header's name, comment and extra are slices of packed
let count = mut r.read(&mut buf)        // 0 at the end, as in Go
r.free(mut allocator)                   // gives the bytes back
```

`Writer` is own: every path ends it with `finish` or `discard`. `Reader.open` decompresses the whole stream at
once, and `read` copies it out in pieces.

## std/collections

- `collections::Set[T]` holds distinct Map keys. `insert` reports whether the key was new, and `remove` reports
  whether it was present.
- A `Deque[T]` pushes and pops at either end.
- A `BinaryHeap[T]` keeps the greatest element first, by the element's usual comparison.

Each has a `with_cap` constructor, `len`, `is_empty` and `free`. Insertion takes an allocator. A pop on an empty
queue or heap returns `none`.

`collections::BitSet[E]` is a set of variants of a payloadless enum with at most 64 variants. It is the smallest
unsigned integer (`u8`, `u16`, `u32` or `u64`) with a bit per variant, copied as a value, and never allocates, so
it suits flags on an event or a style. Bit `int(flag)` is `flag`, so `for`, `.iter()` and printing go in
declaration order. `from_bits` and `bits` speak `u64` whatever the width. Another type, an enum with payloads or
an enum past 64 variants fails to compile, so no function panics.

```
let mods = BitSet.of([Mod.Ctrl, Mod.Shift])   BitSet.one(Mod.Alt)   BitSet[Mod].empty()   BitSet[Mod].all()
BitSet[Mod].from_bits(raw)   mods.bits()                       // raw bits, past the last variant dropped
mods.has(Mod.Ctrl)  has_all(other)  has_any(other)  is_empty()  len()
mods.with(Mod.Alt)  without(flag)  union(b)  intersect(b)  diff(b)  sym_diff(b)  complement()   // new sets
mut mods.insert(flag)  remove(flag)  toggle(flag)  clear()     // in place; insert and remove report a change
for flag in mods { }   mods.iter().count()   "${mods}"         // {Shift, Ctrl}; == and Map keys work
```

Three maps do what the builtin `Map` does not. Keys and values are plain types, `get` copies a value out, and `for`
gives key and value. `BTreeMap` and `SecureMap` store with `put` and `fetch_put`, as `Map` does. All have `len`, `is_empty`, `has`, `get_ptr`, `remove`, `clear` and `free`.

- `BTreeMap[K, V]` keeps its keys sorted by `<`, so a key is a number, a `Str` or a type with a pub `op::cmp`. A float
  key must not be NaN. Every operation on a key is O(log n) whatever the keys are.
- `SecureMap[K, V]` is a hash map for keys that come from outside. It hashes with SipHash-2-4 under a secret of its
  own from the OS, so nobody can choose keys that collide. The builtin `Map` and `Set` have no secret. They are
  faster, and for trusted keys only.
- `SlotMap[T]` makes the keys itself: `insert` returns a `SlotKey`, which finds nothing once its value is removed,
  even when the slot is used again. Use a key only with the map that made it.

```
let mut scores = collections::BTreeMap[Str, int].empty()          // no with_cap: it allocates at the first put
mut scores.put(mut allocator, "bob", 3)                           // stores, whether the key is new or not
let old = mut scores.fetch_put(mut allocator, "bob", 4)           // ?int: the value it replaced
scores.get("bob")  scores.min_key()  scores.max_key()             // ?int, ?Str, ?Str
for name, score in scores { }   for _, mut score in &mut scores { set *score += 1 }   // in key order
for name in scores.keys() { }   scores.values()                   // iterators, in key order

let mut headers = collections::SecureMap[Str, Str].with_cap(mut allocator, 16)   // panics if the OS gives no random bytes
mut headers.put(mut allocator, name, value)
collections::SecureMap[Str, int].with_seed(mut allocator, 16, 1, 2)   // a fixed secret, the same order each run: for tests

let mut ships = collections::SlotMap[Ship].with_cap(mut allocator, 64)
let key = mut ships.insert(mut allocator, Ship(health = 10))      // a collections::SlotKey: ==, and a Map key
if let mut ship = mut ships.get_ptr(key) { set ship.health -= 1 }
let gone = mut ships.remove(key)                                  // ?Ship; from here on ships.get(key) is none
```

Numbers, `bool` and `Str` are `SecureMap` keys as they are; a float is not. A key type of your own needs `op::eq` and
`collections::feed_key`, which feeds each part that `op::eq` compares. A type with only `op::hash` does not compile
as a key.

`json::encode` and `json::decode` take a `SecureMap[Str, V]` or a `BTreeMap[Str, V]` as a JSON object, also as a struct
field. A decoded `SecureMap` gets a fresh secret from the OS. All three maps print their live entries with `"${map}"`.

```
pub #impl(collections::feed_key) fn feed(key: Route, hasher: *mut collections::SipHasher) {
    collections::feed_key(key.method, mut hasher)
    collections::feed_key(key.id, mut hasher)
}
```

## std/heap

`std/heap` (`import "std/heap"`) is the allocator for data freed one by one, such as open documents or an
editor's buffers. Like an arena it reserves its cap of address space at `create` and is made during setup. It is
TLSF, so an allocation and a free both take O(1).

```
let mut documents_heap = #alloc heap::Heap.create(64 * mem::MB, name = "documents")   // commit_now = true: every page now
let mut documents = mut documents_heap.allocator()
let path = fmt(&mut documents, "${dir}/${name}")
path.free(&mut documents)                  // gives the block back; reused by the next allocation that fits
mut documents_heap.free_all()              // everything at once; the cap stays. release = true: its pages go back to the OS
documents_heap.usage()                     // a mem::Usage: cap, in use, peak, allocations
```

- Freeing a pointer the heap did not hand out, or freeing it twice, panics.
- Do not move a `Heap` while an Allocator made from it is in use: the Allocator points at it.

## std/build

`std/build` (`import "std/build"`) gives the build as constants: `DEBUG`, `RELEASE`, `TEST`, `MEMTRACE`, the OS
(`LINUX`, `ANDROID`, `MACOS`, `WINDOWS`, `WASM`, `UNIX`), the CPU (`CPU_X64`, `CPU_ARM64`), `OS` and `ARCH` as text,
and `flag(name)` for `--flag name`. An `if` on them compiles only the arm the build takes, like Go build tags
inside one file; the guide, Build constants, has the rules.

```
if build::DEBUG { check_invariants(&world) }   // gone in --release, and what only it calls
let BUF = if build::WASM then 1024 else 65536   // a top-level constant; it can size a [BUF]u8
if build::flag("profile") { set frames += 1 }  // pomar build . --flag profile
println("${build::OS} ${build::ARCH}")         // linux x64
```

## Str

Every text function is a method on `Str` itself, in the prelude (std/str.pmr), so it needs no import:
`s.trim()`, `s.split(",", body)`, `"x".repeat(mut allocator, 3)`.

- Text is ASCII and byte based. UTF-8 passes through unchanged.
- A part of the input is a slice that shares its bytes, so it does not allocate.
- New text is allocated in the allocator you supply.

```
s.starts_with(p)  s.ends_with(p)  s.index_of(sub) -> ?int  s.contains(sub)  s.contains_byte(b)  s.index_of_byte(b)  s.last_index_of(sub)  s.count_matches(sub)
if let c = s.split_once("=") { c.before; c.after }                            // ?Cut, both slices of s
s.trim()  s.trim_prefix(p)  s.trim_suffix(p)  s.trim_left(cutset)  s.trim_right(cutset)  s.trim_chars(cutset)   // slices
s.trim_space_left()  s.trim_space_right()
for part in s.split_whitespace() { }  for part in s.split(sep) { }  for line in s.lines() { }
s.split_collect(mut allocator, sep)  s.lines_collect(mut allocator)  s.split_whitespace_collect(mut allocator) // Arrays of views
for part in split_byte(s, c',') { }   for part in split_each(s, ",") { }   // the pieces, no Array
join(parts, mut allocator, sep)  s.repeat(mut allocator, n)  s.pad_left(mut allocator, w)  s.pad_right(mut allocator, w, fill = c'.')  s.chars_count()  s.replace(mut allocator, old, new)  s.replace_n(mut allocator, old, new, n)   // new text
s.to_upper_ascii(mut allocator)  s.to_lower_ascii(mut allocator)  a.equal_fold_ascii(b)  s.index_of_fold_ascii(sub)  s.contains_fold_ascii(sub)   // ASCII only; unicode::to_upper(s, mut allocator) is the real one
is_space(b) is_digit(b) is_alpha(b) is_alnum(b) is_upper(b) is_lower(b)   // on a u8
s.parse_int() -> ?int  s.parse_float() -> ?f64  s.parse_bool()  s.parse_int_base(base)  s.parse_uint_base(base)
format_int(n, mut allocator, base)  format_uint(n, mut allocator, base)                             // base 0 reads 0x 0b 0o and a leading 0
```

String edits must fall on code point boundaries, and panic at an invalid offset. Insertion and replacement grow
the buffer through its allocator. The `try_` forms return false, and leave the original text intact, when the
result would exceed the capacity.

```
mut s.splice(mut allocator, from, to, "new")   mut s.insert_str(mut allocator, at, "x")   mut s.remove_range(from, to)   mut s.truncate(n)
if not mut s.try_insert_str(at, text) { /* full */ }   mut s.try_splice(from, to, text) -> bool
```

## std/utf8

`std/utf8` (`import "std/utf8"`, after Go's unicode/utf8): the UTF-8 encoding, with no tables. A code point is a
`u32`.

- Decoding is as strict as Go's. An overlong form, a surrogate, a value past U+10FFFF or a cut-off sequence
  decodes as `utf8::REPLACEMENT` (U+FFFD) and takes one byte.
- Nothing allocates except `to_str`.

```
for cp in s.chars() { }  for at, cp in s.chars_indexed() { }    // the prelude's, no import; at: the byte offset
let d = utf8::decode(s, at)  utf8::decode_last(s, end)  // d.code_point, d.size: bytes taken, 0 at the end
utf8::encode(&mut buf, mut allocator, cp)  encode_at(&mut bytes, at, cp) -> int  to_str(mut allocator, cp)  encoded_len(cp)   // none: invalid code point
utf8::valid(s)  count(s)  valid_cp(cp)  is_start(b)
utf8::is_boundary(s, i)  floor_boundary(s, i)  ceil_boundary(s, i)  truncate(s, max_bytes)   // never split a code point
```

## std/unicode

`std/unicode` (`import "std/unicode"`, after Go's unicode): what code points mean, from the Unicode Character
Database (`unicode::VERSION`). The tables are generated by `tools/gen_unicode.pmr`.

- Classes are the general categories.
- Case mapping is simple: one code point maps to one code point, so `ß` stays `ß`.
- Clusters are the extended grapheme clusters of UAX #29.
- ASCII never reads a table.

```
unicode::is_letter(cp)  is_upper is_lower is_digit is_mark is_punct is_space is_control   // L Lu Ll Nd M P White_Space Cc
unicode::upper(cp)  lower(cp)  digit_value(cp) -> ?int
unicode::to_upper(s, mut allocator)  to_lower(s, mut allocator)  equal_fold(a, b)                 // s itself when nothing changes; folding as Unicode's simple folding
for g in unicode::graphemes(s) { }  next_grapheme(s, at) -> int  grapheme_count(s)   // what a reader calls a character
```

## std/regex

`std/regex` (`import "std/regex"`): regular expressions in RE2 syntax, matched leftmost-first like Go. It is a
port of the engine in mujs. The file's header lists the syntax.

- Offsets are byte offsets. UTF-8 is matched by code point.
- `\d \s \w \b` are ASCII only. `(?i)` folds Unicode case as Go does.
- Beyond RE2 it has lookahead and back-references. It has no lookbehind and no `\p{..}`.
- It is a backtracker with its own stack, so long lines cost no native stack. A match that needs more than
  `regex::MAX_STEPS` steps gives up and counts as no match.

Compilation returns `BadRegex` when its input does not fit the allocator. Matching work is freed on a heap. In
an arena it remains until `free_all`. Do not use the same allocator concurrently in several matchers.

```
let re = regex::Regex.compile(mut allocator, "(?P<k>\\w+)=(\\d+)") orelse return   // BadRegex { at, why }
let re = regex::Regex.must(mut allocator, "\\bif\\b")                    // panics on a bad pattern: for patterns in the source
re.find(mut allocator, s)  re.find_at(mut allocator, s, from)  -> ?Match              // m.start, m.end
for m in regex::matches(&re, mut allocator, s) { }                     // all, as Go: no overlap, no empty match right after one
re.find_all(mut allocator, s)  re.is_match(mut allocator, s)
regex::free(re, mut allocator)                                         // its buffers go back; scratch of compile is gone already
let caps = re.captures(mut allocator, s) orelse return                 // 2 offsets per group, -1 for one that took no part
re.group(&caps, s, 1)  re.groups()  re.group_index("k")  // ?Str, int, ?int
re.replace_all(mut allocator, s, "$2=\${k} $$")  regex::quote(mut allocator, s)  re.literal_prefix()   // Prefix { lit, complete }
```

## std/json

`std/json` (`import "std/json"`): RFC 8259, strict (JSONTestSuite's y_ files parse, its n_ files do not). It has
a `Value` tree, a writer that nests with blocks, a reader that pulls one value at a time, and automatic `encode`
and `decode` for plain structs.

- Numbers keep their text, so big ids keep every digit.
- Unescaped strings are slices of the parsed text. Keep the input alive while decoded `Str` fields are in use.
  `String` fields copy the text into the supplied allocator.
- `Value.parse` returns `BadJson` when the allocator is full. Its diagnostic text needs no allocation.
- Printing a `Value` streams through the output writer with a fixed nesting stack.
- Both directions stream. `encode` writes into one `json::Writer`. `decode` reads from one `json::Reader`, a
  position in the text, straight into the type: it builds no `Value` tree, and a member that no field reads costs
  no memory.
- `decode` stops at the first thing wrong in the text. A member of the wrong type is reported before a syntax
  error that comes after it.
- An `Array` nested 16 levels or less is allocated once, at its exact size. Its items wait in the stack until
  the closing `]`, so no text is read twice. Past 16 KB of waiting items the rest of the array is counted first,
  which reads that text once more. A `Map` is always counted first. A deeper `Array` or `Map` grows by doubling.
- A document too large to hold as text goes out a buffer at a time. `json::Writer.streaming(mut allocator, indent,
  &mut sink, send)` calls `send(&mut sink, bytes)` for each full buffer, 64 KB unless `buf_cap` says otherwise, and
  `json::flush(&mut w)` sends the rest and tells whether every send succeeded. A string longer than the buffer
  leaves in pieces, so the memory is that one buffer whatever the size of the document.
- Parsing and decoding can retain scratch in the supplied allocator, so use a cycle arena when you discard a
  whole document.

```pmr
struct Point { x: int, y: int }
let text = json::encode(mut allocator, Point(x = 1, y = 2))           // {"x":1,"y":2}
let p = json::decode[Point](mut allocator, text) orelse e { panic(e) } // JsonError = BadJson | Mismatch { path, why }
let v = json::Value.parse(mut allocator, text) orelse e { panic(e) }        // BadJson { at, why }; MAX_DEPTH nesting
let q = json::from_value[Point](&v, mut allocator) orelse e { panic(e) }    // a tree you hold, read into a type
```

How structs convert:

- Every declared field, private ones included, becomes an object member, in declaration order. A `std/` struct with
  private fields (`SlotMap`, `SlotKey`, `BitSet`) is the exception: it converts only if it defines JSON hooks.
- Nested structs, generic structs, `?T`, `Array[T]` and `Map[Str, T]` compose automatically. For keys from outside,
  use `collections::SecureMap[Str, T]` or `collections::BTreeMap[Str, T]` in place of `Map`.
- The members come in any order. Missing optional fields become `none`. Missing required fields fail. Unknown
  keys are skipped, checked as JSON only. For duplicate keys the last value wins, and each one must fit the field.
- Even an empty struct requires an object.
- Errors name paths such as `users[2].name`.
- An unsupported field produces a compile-time diagnostic that names it. Pointers, own resources and enums
  need an explicit representation.

Custom `pub` functions in the type's module override either direction independently. Encoding keeps one shared
mutable writer. Decoding keeps one shared mutable reader and returns the constructed value. A hook reads the value
the reader is at and leaves the reader after it:

```pmr
pub #impl(json::to_json) fn write_json(p: Point, w: *mut json::Writer) {
    json::object(mut w, {
        json::field(mut w, "horizontal", p.x)
        json::field(mut w, "vertical", p.y)
    })
}
pub #impl(json::from_json) fn read_point(r: *mut json::Reader, allocator: *mut mem::Allocator) -> Point | json::JsonError {
    let mut x: ?int = none
    let mut y: ?int = none
    json::expect_object(mut r, mut allocator) orelse return
    loop {
        let key = (json::next_key(mut r, mut allocator) orelse return) orelse break   // none: the closing }
        if key == {
            "horizontal" => set x = some(json::member[int](mut r, mut allocator, key) orelse return)
            "vertical"   => set y = some(json::member[int](mut r, mut allocator, key) orelse return)
            else         => json::skip_value(mut r) orelse return
        }
    }
    return Point(x = json::required(x, "horizontal") orelse return, y = json::required(y, "vertical") orelse return)
}
pub #impl(json::from_json) fn read_mode(r: *mut json::Reader, allocator: *mut mem::Allocator) -> Mode | json::JsonError {
    let word = json::from_json[Str](mut r, mut allocator) orelse return             // an enum written as a word
    return Mode.parse(word) orelse json::Mismatch(path = "", why = "not a mode")
}
```

- `json::from_json[T](mut r, mut allocator)` reads one value and selects the hook by its successful return type.
  The parameters of a generic hook are inferred from that type. The result is `T | json::JsonError`, since any
  read can meet text that is not JSON.
- An object: `json::expect_object(mut r, mut allocator)`, then `json::next_key(mut r, mut allocator)` for each
  member. After a key, read the value or `json::skip_value(mut r)` it. `json::member[T](mut r, mut allocator, key)`
  reads it and adds the key to any mismatch path. `json::required(found, key)` is the value or the `Mismatch`
  "missing".
- An array: `json::expect_array(mut r, mut allocator)`, then `json::next_item(mut r)` before each element, until
  it gives false. `json::size_hint(r)` counts the items or members still to come, to size an `Array`: call it
  right after the `expect_` call, or after a whole value.
- `json::peek(mut r)` is the `json::Kind` of the next value, which stays unread.
- A hook that needs its members in an order of its own, such as a tag that says how to read the rest, reads that
  part as a tree: `let v = json::from_json[json::Value](mut r, mut allocator) orelse return`, then `v.get("type")`.
- `json::from_value[T](&v, mut allocator)` decodes a tree you hold. It writes the tree as text and reads that, so
  the text stays in the allocator.
- By hand: `let mut r = json::Reader(text)`, the reads, then `json::finish(&mut r)`, which checks that only
  whitespace is left. `json::decode` is these three steps.

```
v.get("k")  v.at(0)  v.pointer(mut allocator, "/a/0")  -> ?Value      v.len()  v.kind() -> json::Kind (Null Bool Number String Array Object; prints as "array")  v.is_null()
v.as_str()  v.as_int()  v.as_f64()  v.as_bool()         // ?T; as_int only for integer text that fits
for x in json::items(&v) { }  for k, x in json::members(&v) { }
json::put(&mut obj, mut allocator, "k", json::Value.number(mut allocator, 1.5))  json::append(&mut arr, mut allocator, json::Value.integer(mut allocator, 3))  json::Value.new_object(mut allocator)
println(v)  json::encode(mut allocator, x)  json::encode_indent(mut allocator, x, 2)
let mut w = json::Writer(mut allocator, 2)                        // 0: compact
json::object(&mut w, { json::field(&mut w, "id", 7); json::key(&mut w, "xs"); json::array(&mut w, { ... }) })
json::write(&mut w, x)  json::null(&mut w)  json::raw(&mut w, text)  json::finish(&w)
json::build(mut allocator, 2, { mut w => ... })                        // a Writer, handed to the block, and its text
```

The library supplies conversions for bool, every number type, `Str`, `String` and `Value`, as well as the
containers above. Slices and fixed arrays also encode. `finish` panics while an object or array is open.
Encoding NaN or infinity panics.

## std/toml

`toml::Doc.parse(mut allocator, text)` reads a TOML 1.0 document. `toml::validate(mut allocator, text)`
checks it and discards the result. Both return `TomlError = BadToml | MemoryFull` on failure.
`BadToml` gives the reason in `why` and counts `line` and byte column `col` from 1.

```pmr
let mut writer = toml::Writer(mut allocator)
mut writer.table(mut allocator, "server")
mut writer.kv_int_array(mut allocator, "ports", [8080, 8081])
let doc = toml::Doc.parse(mut allocator, writer.finish()) orelse return
let root = doc.root()
if let first = root.path("server.ports.0") { println(first.as_int() orelse 0) }   // 8080
for key, value in root.members() { println(key, " ", value.len()) }   // server 1
```

- A `Value` points into its `Doc`. Keep the document in place and the input alive while reading it.
  Unescaped strings and keys share the input. On a heap, call `doc.free(mut allocator)` when done.
- `get("a.b")` looks up one literal key. `path("a.b")` walks two keys. In an array, `at(0)` reads the
  first item. All three return `?Value`. Use `for item in value.items()` for arrays and `members()` for
  tables, both in input order.
- `as_str()`, `as_int()`, `as_f64()`, `as_bool()` and `as_datetime()` give `none` on a type mismatch.
  `as_f64()` also accepts integers. Dates and times keep their original spelling as a `Str`.
- A `Writer` emits lines in call order. Write root keys before the first `table` or `array_table` header.
  It leaves duplicate checks to the parser. `finish()` shares the buffer until the next write.

## std/bin

`std/bin` (`import "std/bin"`, after Go's encoding/binary) reads and writes numbers in bytes.

- Reads take `[]u8` and puts take `[]mut u8`, so an `Array[u8]`, a `[N]u8` and a slice all work without
  allocating.
- Appends take an `allocator` and grow the `Array[u8]` when it is full.
- An out-of-range offset panics, for example `bin::u32le: offset 10 + 4 past length 12`.

```
bin::u32le(b, at)  u16 u64 i16 i32 i64 f32 f64, and the be forms     // read at a byte offset
bin::put_u32le(&mut b, at, x)                                          // overwrite, same set
bin::append_u32le(&mut b, mut allocator, x)                            // push 4 bytes at the end, as push does
let u = bin::uvarint(b, at)  // u.value, u.size: bytes used, 0 = cut short, negative = overflow (as Go)
bin::varint  put_uvarint put_varint append_uvarint append_varint uvarint_len   // LEB128, zigzag for varint
```

## The prelude and std/os

`std/core`, `std/str`, `std/array`, `std/map`, `std/string`, `std/mem` and `std/op` are the prelude (guide: Builtins, Str,
Array and Map; `mem::` and `op::` work with no import). They are in every program and are never imported. A function of your own module may have the same name as
one of them. Then `str::len(s)` or `array::len(a)` names the prelude one as written.

`let view = #unsafe xs.unchecked()` borrows an array or slice as an `UncheckedSlice[T, ro]` without copying.
For writes, use `let mut view = #unsafe mut xs.unchecked()` on a writable source to get an `UncheckedSlice[T, mut]`.
The compiler lowers `view[i]` directly to a buffer access (`N_INDEX`) for reads, writes and addresses.
Debug builds check bounds at the index expression. `--release` emits no bounds checks for this view.
Keep the buffer alive and in place. Every index must be in `0..view.len()`. Use `view.as_slice()` for checked reads.

Reading and writing a Map:

- `m[k]` reads a value that must be there, and panics otherwise. `get(m, k)` is the read that may miss.
- `set m[k] = v` puts a value, whether the key is new or not.
- `set m[k] += 1`, `&mut m[k]` and a write to a field of `m[k]` need the key to exist.
- A new key may move the entries, even in a Map that does not grow. Once a quarter of the slots belong to
  removed keys, the Map first puts every entry back in place, so lookups stay short.
- A pointer from `get_ptr` or `&mut m[k]` holds until the next new key.

Map keys:

- Keys compare field by field, and text by its bytes. A struct, an optional or an enum's payload compares by its
  parts, and a pointer by its address.
- A struct or enum can define `op::eq(a: T, b: T) -> bool`, for the key or for a part of it. The Map then
  compares through it, and hashes through the type's `op::hash(x: T) -> u64`, which the type therefore needs.
  Equal keys must hash the same.
- Floats compare by their bytes, so `-0.0` and `0.0` are two keys and a NaN is never found.
- A key cannot hold an Array, a Slice or a Map. A pointer to one is fine.

A Map of own values:

- Fill it with `set m[k] = own v` (the key must be new, otherwise it panics) or
  `mut m.fetch_put(mut allocator, k, own v)` (returns any replaced value as `?own V` to consume).
- Swap a value with `mem::replace(&mut m[k], own v)`.
- Empty it with `for k, v in consume(own m)`, or with `for k, v in free(own m, mut allocator)`, which also gives
  the tables back.

`std/os`:

- `args() -> Array[Str]`
- `read_file(mut allocator, path) -> Array[u8] | IoError` and `read_text(mut allocator, path) -> Str | IoError`
- `write_file(path, data: []u8) -> Nothing | IoError`
- `remove_file(path) -> Nothing | FsError`
- `stat(path) -> FileInfo | IoError` with `size` in bytes, `mtime` in seconds since 1970, and `is_dir`
- `file_size(path) -> int | IoError`
- `file_mtime(path) -> f64 | IoError`, in seconds since 1970
- `read_file_at(mut allocator, path, offset, n) -> Array[u8] | IoError`, which gives fewer bytes at the end of the file
- `make_dir(path) -> Nothing | DirFailed`, which makes one folder. A folder that already exists is fine.
- `read_stdin(mut allocator) -> Str`
- `now() -> f64`, `sleep(s)` and `exit(code)`
- `NAME`, the OS of the build: `"linux"`, `"macos"`, `"windows"` or `"wasm"`

Everything in `std/os` also works under wasm, through the host in `rt/wasm/core.mjs`. There `sleep` does nothing,
and in a browser a file's time is when the page loaded or wrote it.

`std/web` is the frame loop and the input events; see the guide, The browser.

## std/time

`std/time` (`import "std/time"`): the monotonic clock in whole nanoseconds, for measuring. `os::now()` is the same
clock as an f64 of seconds.

```
let start = time::Instant.now()                       // Instant
let took = time::Instant.now() - start                // Duration; or start.elapsed()
println(took)                           // 1.52ms: ns, us, ms or s, up to three decimals
if took > time::Duration.from_ms(16) { }               // from_nanos from_us from_ms from_secs(f64); + - * k / k == < ...
took.nanos()  took.us()  took.ms()  took.secs()
time::unix_nanos()                            // the wall clock: ns since 1970 UTC; it jumps when the clock is set
time::utc_offset()                            // seconds local time is ahead of UTC now: 3600 in Berlin in winter
let d = time::Date.today()                         // Date { year, month, day }; time::Date(y, m, d), d == e
time::weekday(d)  add_days(d, n)  add_months(d, n)  days_between(a, b)  days_in_month(y, m)  is_leap(y)  from_unix(secs)   // weekday 0 is Sunday
```

## std/flag

Command-line flags, after Go's `flag`. Each `add_` call registers one flag and returns a typed handle; `get`
reads it after `parse`. `bool`, `int` and `uint` are keywords, so the functions are `add_bool`, `add_int`, `add_uint`,
`add_float`, `add_str`, `add_duration` and `add_str_list`.

```
let mut flags = flag::FlagSet(mut allocator, "serve")          // the name heads the usage text
let port      = mut flags.add_int(mut allocator, "port", 8080, "port to listen on", alias = "p")
let verbose   = mut flags.add_bool(mut allocator, "v", default = false, usage = "log every request")
let config    = mut flags.add_str(mut allocator, "config", "", "read config from `file`")   // -config file in the usage
let includes  = mut flags.add_str_list(mut allocator, "I", "add a search `dir`")           // every -I, in order
mut flags.parse_or_exit(mut allocator, os::args())   // -h: usage on stdout, exit 0; an error: it and usage on stderr, exit 2
port.get(flags)  verbose.is_set(flags)  includes.get(flags)   // int, bool, []Str
flags.args()  flags.arg(0)  flags.narg()  flags.nflag()       // what follows the flags; how many flags were given
```

- Parsing is Go's. `-name` and `--name` are one flag. A value is `-name=v` or the next argument, so `-n -42` works.
  A bool flag takes only `-name` or `-name=false`, and never the next argument.
- Parsing stops at the first argument that is not a flag, or at a bare `-`, which both stay in `args()`. It also
  stops after `--`, which is dropped.
- A flag given twice keeps the last value; a str_list keeps all. `nflag` counts each flag once.
- `parse` returns `?flag::FlagError`: `HelpRequested | BadSyntax | UnknownFlag | MissingValue | InvalidValue`, each
  printing Go's message. `-h` and `-help` give `HelpRequested` unless the program registers that name.
- Ints and uints take Go's prefixes (`0x`, `0b`, `0o`, a leading `0`). A duration is `time::Duration` written as Go's
  `ParseDuration` reads it: `1h30m`, `1.5s`, `250ms`, `-2us`; past int nanoseconds it is `InvalidValue`, never a panic.
- `str` values and list elements are slices of the args given to `parse`: no copy.
- `usage(mut allocator)` is Go's `PrintDefaults`, sorted by name. `lookup(name)` gives a `flag::Info`, and so do
  `for info in flags.visit()` (set flags) and `visit_all()` (all), in registration order.
- `flags.free(mut allocator)` gives the tables and the lists back to a heap.

## std/process

`std/process` (`import "std/process"`): run other programs, after Go's `exec.Cmd` and Rust's `Child`.

- There is no shell: the arguments arrive as they are.
- A `Child` is own and ends with `wait`. Its pipes are `os::File` values that you take out of it.
- A nonzero exit is a `Status`, not an error. `NoProgram` and `SpawnFailed` are errors.
- Output capture returns `CaptureError` on failure, including `os::OpFailed` when reading a pipe fails.
- Under wasm every spawn returns `SpawnFailed`.

```
let o = process::Output.capture(mut allocator, mut stderr_allocator, process::Cmd(mut allocator, "git", ["status", "--porcelain"])) orelse return
o.status.code  o.status.success()  o.stdout  o.stderr         // Array[u8]; both pipes drain while the program runs
let mut c = process::Cmd.program(mut allocator, "clangd")                         // cmd(mut allocator, name, []) cannot type the empty list
set c.stdin = process::Stdio.Pipe                              // Inherit (the default), Pipe or Null; Stdout for stderr: with stdout, in order
set c.stdout = process::Stdio.Pipe
set c.dir = some("/src")                                       // also process::arg, process::set_env, clear_env
let own ch = process::Child.spawn(mut allocator, c) orelse return
let own to = process::take_stdin(&mut ch)                      // os::write it, os::close it for EOF
let own from = process::take_stdout(&mut ch)                   // os::read, os::lines; may move to a thread
process::poll(&mut ch)  process::kill(&mut ch)  process::pid(&ch)   // poll: ?Status, never waits
process::terminate(&mut ch)                                    // SIGTERM, which the program may catch; TerminateProcess under windows
set c.group = true                                             // the child leads a group (a job object under windows): kill and terminate end what it started too
let st = process::wait(own ch)                                 // closes the pipes still in it
process::Status.run(mut allocator, c)  process::which(mut allocator, "git")                         // run: Status; which: ?Str from PATH
```

Under windows a child gets one command line. It holds the program's path as `path::clean` writes it, with
backslashes so that `cmd.exe` does not take `/Windows/...` for its switches. Each argument is quoted the way the C
runtime splits it back.

A program that parses its command line its own way needs `set c.command_line = some(line)`. The line is used
whole, program word included, as given. The field does nothing on other systems.

## std/net

`std/net` (`import "std/net"`): TCP connections, modelled on Go's `net.Conn`. `Conn` and `Listener` are own,
so each must reach `close`. Every call that can fail returns a `NetError`:
`ConnectFailed{addr, reason} | ListenFailed{addr, reason} | NetFailed{op, reason} | TimedOut`.
Writing to a peer that has closed gives `NetFailed` instead of killing the program with SIGPIPE.

The sockets are C code (`std/c/net.c`). A wasm build has no sockets, so there every call fails with
the reason `no sockets under wasm`. Looking up a name (`getaddrinfo`) and TLS keep memory in the C heap,
outside any arena, yet `dial`, `listen`, `resolve` and the http client are not marked `#alloc`. That is a
known gap; [defaults](defaults.md) says how to keep it to setup.

```
let own c = net::Conn.dial(mut allocator, "example.com", 80) orelse return   // a name or an address, IPv4 or IPv6
net::write(&mut c, mut allocator, data) orelse e { ... }   // all of it
let n = net::read(&mut c, mut allocator, &mut buf) orelse e { ... }   // 0 at the end; net::read_all(&mut c, mut allocator) -> Array[u8]
net::set_timeout(&mut c, 5.0)  net::shutdown_write(&mut c)  c.peer    // TimedOut leaves c usable
let address = net::Address.resolve(mut allocator, "example.com", 80) orelse e { ... }   // once, at setup
let own c = net::Conn.connect(mut allocator, &address) orelse e { ... }   // no lookup: no C allocation
let own l = net::Listener.listen(mut allocator, "127.0.0.1", 0) orelse e { ... }   // port 0: the OS picks, net::port(&l) says which
let own c = net::Conn.accept(mut allocator, &l) orelse e { ... }   // several threads may accept on one l
```

## std/http

`std/http` (`import "std/http"`): HTTP/1.1 on `std/net`, for `http://` and `https://` (through `std/tls`).

- The client opens one connection per request.
- It follows redirects only when told how many (`redirects = 5`).
- A 404 is a `Response`, not an error.
- Errors: `HttpError = TlsError | BadUrl{url, why} | BadMessage{why} | TooManyRedirects{url, redirects}`.
- Bodies come with Content-Length or chunked, and go out with Content-Length.

```
let r = http::Response.get(mut allocator, "https://example.com/x") orelse e { ... }   // r.status r.headers r.body
http::Response.get(mut allocator, url, redirects = 5)                  // follows 301 302 303 307 308; get, post and send all take it
http::Response.post(mut allocator, url, "application/json", body)  http::Response.send(mut allocator, "PUT", url, [http::Header(name = "X-A", value = "1")], body)
http::header(r.headers, "content-type")        // ?Str, any case
fn hello(state: *Server, r: *http::Request, allocator: *mut mem::Allocator) -> http::Response { // r.method r.path r.query r.version r.headers r.body
    return http::Response.text(mut allocator, 200, "hi")                // also html(mut allocator, status, s), bytes(mut allocator, status, type, b), add_header(&mut resp, n, v)
}
http::Response.send_to(mut allocator, &address, "GET", "http://example.com/x", [], "")   // plain http to a resolved address: no lookup, no redirects
#alloc http::serve(mut allocator, "0.0.0.0", 8080, &server, hello) orelse e { ... }   // workers = 8 threads, keep-alive; returns only if it cannot listen
#alloc http::serve(mut allocator, "0.0.0.0", 443, &server, hello, tls = some(id))     // https, id a tls::Identity
#alloc http::serve_on(mut allocator, &l, &server, hello, workers = 2)         // on your own listener; never returns
fn answer(allocator: *mut mem::Allocator, l: *net::Listener) { // caller frees a request arena after each response
    let own x = http::Exchange.next(mut allocator, l) orelse return   // a bad request got a 400; next(mut allocator, l, tls = some(id)) for https
    http::respond(own x, mut allocator, http::Response.text(mut allocator, 200, "hi"))     // and the connection closes
}
http::query_value(mut allocator, r.query, "q")  http::decode(mut allocator, s)  http::encode(mut allocator, s)  http::status_text(404)
```

## std/log

`std/log` (`import "std/log"`) prints leveled lines to stderr; the guide shows the calls. What differs from Go's
`log`:

- There is no logger value: one level and one destination for the process. `LOG_LEVEL=debug|info|warn|error|off`
  sets the level, and `log::set_level(log::Level.Warn)` wins over it.
- The message is a `#text` parameter, so an interpolation goes straight into a fixed 4 KB line buffer with no
  allocator. `log::debug` is gone from a `--release` build, message and all.
- `to_file(path)` appends to a file without color and opens it for every line, so a crash loses nothing;
  `to_stderr()` goes back. Lines from several threads never mix.
- `set_time(false)` leaves the time out, for output that must not change between runs.

## std/fetch

`std/fetch` (`import "std/fetch"`): the browser's `fetch`, for a program that runs frames. It is polled, not
awaited: start a request, ask `done()` on later frames, then `finish` it.

- A `Request` is own and ends with `finish` or `abort`. Several can be in flight.
- The answer is an `http::Response`, and the errors are `http::HttpError`s.

```
let own r = fetch::Request.get("/state")                  // relative to the page; goes out now
fetch::Request.post(url, "application/json", body)  fetch::Request.send("PUT", url, headers, body)
if r.done() { let resp = fetch::finish(own r, mut allocator) orelse e { ... } }   // body, headers in allocator
fetch::abort(own r)                                       // running or not: the page aborts it
```

How it differs from `fetch`:

- `start` copies the method, url, headers and body out of the program's memory, so they can be freed before
  `finish`. Only `finish` allocates, in the allocator it is given.
- Redirects are followed, 20 at most. A 404 is a Response.
- The errors: no answer is a `net::ConnectFailed` (in a browser its `addr` is the URL and its `reason` the
  browser's message), more than `http::CLIENT_TIMEOUT` seconds in all is a `net::TimedOut`, a URL that cannot
  be parsed is an `http::BadUrl`, and a body past `http::BODY_MAX` or the allocator's room is an `http::BadMessage`.
- `finish` before `done()` panics in a browser.
- Natively, `done()` is always true and `finish` sends the request through std/http and waits for it. Under
  `--target wasm` in node, the host sends it at the start and waits. Neither has a page, so a relative URL is a
  `BadUrl` there.

The page side is `host_fetch_*` in rt/wasm/core.mjs, over `io.fetch`, which web.mjs's `pageFetch` makes from the
page's `fetch`.

## std/web

`std/web` (`import "std/web"`) is the frame loop and the input for `--target web`; the guide, The browser, shows the
loop. The rest of it:

```
let size = web::Size.canvas()   web::scale()   web::now()   // canvas pixels; canvas pixels per CSS pixel; seconds
web::set_cursor(web::Cursor.Pointer)   web::set_title("Editor")   web::clipboard_write(text)   web::prefers_dark()
if e as web::Event.Paste { let text = web::text(&e.value, mut allocator) orelse return true }   // the pasted text, copied out
let cost = web::Frame()         // the last frame: ms, the bytes its arena held, allocations
```

The same program runs natively and under `--target wasm`: there `run` loops until the frame returns false, and no
events come.

## std/tls

`std/tls` (`import "std/tls"`): TLS 1.2 with BearSSL (no 1.3), vendored in `std/c/bearssl`. Only ECDHE with
ChaCha20-Poly1305 or AES-GCM is offered. There is no TLS under wasm.

- A client always checks the certificate chain against `Roots`, and the certificate against the host. The host
  is a name or an IP address (checked in the subjectAltName). There is no switch to turn this off.
- `system_roots(mut allocator)` reads `SSL_CERT_FILE` if it is set, otherwise the system bundle (the ROOT store
  on windows). It does this once per program.
- `Conn` wraps a `net::Conn` and is own.
- Errors: `TlsError = NetError | TlsFailed{reason}`, where the reason is in words ("certificate is for another
  host").
- A program links only the TLS it can reach: a server with no `tls::Identity(...)` has no TLS server in it.

```
let own c = tls::Conn.connect(mut allocator, "example.com", 443) orelse e { ... }        // dial plus the handshake, system roots
let own c = tls::Conn.client(mut allocator, own raw, "example.com", roots) orelse e { ... }   // on a net::Conn you dialled
tls::write(&mut c, mut allocator, data)  tls::read(&mut c, mut allocator, &mut buf)  tls::read_all(&mut c, mut allocator)  tls::set_timeout(&mut c, 5.0)  tls::close(own c)
let roots = tls::Roots.from_pem(mut allocator, ca_pem) orelse e { ... }   // tls::Roots.system(mut allocator); tls::len(roots)
let id = tls::Identity(mut allocator, cert_pem, key_pem) orelse e { ... } // chain leaf first, RSA or EC key; once, shared by threads
let own c = tls::Conn.server(mut allocator, own raw, id) orelse e { ... }      // the handshake; set a timeout on raw first
```

## std/tui

`std/tui` (`import "std/tui"`): terminal UIs in immediate mode, after ratatui's cell buffer and Dear ImGui's
widgets.

- Each frame draws the whole screen from the program's state. `show` writes only the cells that changed.
- A frame carries the one event that woke it. Widgets read it as they draw, and return what happened.
- A widget that used the event marks it as taken, so check the program's own keys after the widgets.
- Tab and shift+tab move the focus through the widgets in drawing order. A click gives focus.
- The cell buffers come from a persistent setup allocator and are capped at the maximum screen size. A separate
  frame arena holds rows and formatted text, and is freed after each frame.
- While the UI is up, stderr is held and shown after `close`. Exit, a panic included, gives the terminal back.
- It runs on Unix and on Windows 10+ (the console in VT mode). Under wasm `open` fails.

The demos in `examples/tui/` include the editor, widgets and animated cursor. `test/tui.sh` exercises the demos in a pty.

```
let own t = tui::Terminal.open(mut persistent, max_width = 512, max_height = 256) orelse return
let mut allocator = mut frame_arena.allocator()
loop {
    let mut f = tui::Frame(&mut allocator, &mut t)                  // waits for an event, or the tick animate asked for; wait = some(0.1) at most that long
    let r = tui::rows(&mut allocator, f.area, [tui::Size.Len(1), tui::Size.Fill(1)])   // also cols; Len Percent Min Fill(weight), gap =
    tui::text(&mut f, r[0], "hi", style = tui::Style().fg(tui::RED).bold(), wrap = true, align = tui::Align.Center)
    let inner = tui::block(&mut f, r[1], title = "list", border = tui::Border.Rounded)   // the rect inside
    if tui::list(&mut f, &mut allocator, inner, items, &mut state) { }  // state = tui::ListState(); true on enter
    if tui::pressed(&mut f, tui::Key.Q) or tui::pressed(&mut f, tui::Key.C, ctrl = true) then break   // shift = , alt =
    tui::show(&mut f)
    mut frame_arena.free_all()
}
tui::close(own t)
tui::input(&mut f, mut allocator, r, &mut s, hint = "name")  button(&mut f, r, "OK")  checkbox(&mut f, r, "on", &mut b)  // bool
tui::tabs(&mut f, r, titles, &mut i)  gauge(&mut f, r, 0.4, style = bar, gradient_end = other)  line_gauge(&mut f, r, 0.4)  // gradient_end: a gradient
tui::sparkline(&mut f, r, values)  scrollbar(&mut f, r, top, total, shown)  put(&mut f, x, y, s)  fill(&mut f, r, style)
tui::textarea(&mut f, mut allocator, r, &mut s, hint = "")    // several lines, wrapped; true when s changed
let inner = tui::viewport(&mut f, r, total, &mut sc)   // sc = tui::ScrollState(); draw row i at inner.y + i - sc.top
tui::pager(&mut f, mut allocator, r, s, &mut sc)              // s wrapped and scrolled in a viewport
tui::select(&mut f, r, options, &mut i)         // a field with a popup list; true when i changed
if let i = tui::menu(&mut f, x, y, items, &mut open) { }   // a popup while open; the index picked
tui::next_focused(&f, r)  again(&mut f)          // will the next widget have focus; the next frame now, no event
f.event  typed(&mut f)  clicked(&mut f, r)  focusable(&mut f, r)  take(&mut f)  cursor(&mut f, x, y)   // your own widgets
tui::input(&mut f, mut allocator, r, &mut s, mask = 0x2022, suggest = names, invalid = "too short")   // password dots; tab takes the dim suggestion; red message under r
tui::list(&mut f, mut allocator, r, items, &mut state, filter = q, rank = true, desc = notes)   // fuzzy filter (tui::filtered gives the shown indexes), two-line items
tui::checklist(&mut f, mut allocator, r, items, &mut flags, &mut state)  radio(&mut f, r, options, &mut i)  // space flips flags[i]; (•) group
tui::table(&mut f, mut allocator, r, header, rows, widths, &mut ts, cells = true, sortable = true)   // ts = tui::TableState(); s sorts, scrolls sideways; selected_row(mut allocator, rows, &ts)
tui::textarea(&mut f, mut allocator, r, &mut s, numbers = true, words = true)   // line numbers, wrap at words; ctrl+z / ctrl+y undo and redo
tui::spans(&mut f, mut allocator, r, [tui::span("a "), tui::span("b", style = bold)])  spans_height(mut allocator, items, w)   // styled text wrapped across spans
if let yes = tui::confirm(&mut f, mut allocator, "Quit?", "Sure?", &mut asking) { }   // Reply.dialog(&mut f, mut allocator, ...) -> Reply.Picked(i) | Cancelled for your own buttons
let mut log = tui::Log(mut allocator, 500); mut log.push(line)  log.len()  log.get(i)  mut log.clear()  tui::log_view(&mut f, r, &log, &mut state)   // Log(mut allocator, 500, room = 65536): one buffer, made once
tui::pad(r, left = 2, top = 1)  place(r, w, h, horizontal = tui::Align.Right, vertical = tui::VAlign.Bottom)   // place alone centers
tui::spinner(&mut f, x, y, tui::Spinner.Dot, os::now())  // tui::SPINNERS lists them all; spinner_frame(kind, t) is the text
tui::help(&mut f, r, ["q", "quit", "?", "more"])  paginator(&mut f, mut allocator, r, page, count, dots = false)   // cut to fit with "…"; dots or "n/m"
tui::toast(&mut f, area, "Saved", age, life = 2.0, corner = tui::Corner.TopRight)   // the program counts age; true while it shows
if tui::tree(&mut f, mut allocator, r, &mut nodes, &mut ts) { }      // nodes: Array[tui::Node(label, depth, open)]; ts = tui::TreeState(); ts.sel indexes nodes
if extras::calendar(&mut f, mut allocator, r, &mut cs, time::Date.today()) { }   // import "std/tui/extras"; cs = extras::CalendarState(time::Date.today()); time::Date has date, weekday, add_days, add_months
if let path = tui::file_picker(&mut f, mut allocator, r, &mut fs) { }  // fs = tui::FileState(mut allocator, dir, ext = ".pmr"); file_dir(&fs); read once per folder, file_refresh
let mut c = tui::Canvas(mut allocator, 20, 5); mut c.line(0, 0, 39, 19, style = s)  mut c.rect(.., fill = true)  mut c.circle(cx, cy, r, fill = true)  mut c.plot(x, y)  mut c.clear()  draw_canvas(&mut f, r, &c)   // braille dots; lines are cut to the canvas
tui::bar_chart(&mut f, mut allocator, r, [tui::Bar(label = "a", value = 3.0, style = s)])  group_chart(&mut f, mut allocator, r, groups)  line_chart(&mut f, mut allocator, r, datasets, &x_axis, &y_axis)
extras::big_text(&mut f, r, "12:45", style = s, gradient_end = other, scale = 2, align = tui::Align.Center)  // std/tui/extras; 4 rows high (BIG_TEXT_H); big_text_width(s)
let lines = extras::markdown_lines(mut lasting, src, w)  extras::draw_markdown(&mut f, r, lines, top = n)   // headings, lists, quotes, tables, fenced code, OSC 8 links; lay out once per (src, w); MarkdownStyle() to restyle
tui::name_next(&mut f, "search")  set_focus(&mut f, "search")  is_focused(&f, "search")  clear_focus(&mut f)  focus_id(&mut f, "mine", r)   // named focus: it follows the widget
tui::taken(&f)  wheel(&mut f, r)    // for widgets of your own: was the event used; the wheel over r, -1 / 0 / 1
tui::overlay(&mut f, r, { ... })  tui::clipped(&mut f, r, { ... })  cell(&f, x, y)  set_cell(&mut f, x, y, cp, style = s)  dim_rect(&mut f, r)  tint(&mut f, r, color, 0.3)   // draw cut to r; read and restyle what is drawn
tui::set_theme(&mut t, tui::Theme.vivid())  set f.theme.selected = tui::Style().bg(c)   // Theme(): the default; text muted strong accent selected selected_idle field hit danger border surface scrollbar note
tui::gradient_text(&mut f, x, y, s, from, to, style = bold)  badge(&mut f, x, y, "New", style = s)  ease(t)   // shaded text, a tag, 0..1 slow at both ends
tui::animate(&mut f, fps = 120)  animating(&f)  f.time  f.dt   // the next frame on a steady tick; seconds since open, since the frame before
let mut s = tui::Spring(pos = 0.0); if mut s.step(target, f.dt, freq = 18.0, damping = 1.0) { tui::animate(&mut f) }   // Spring2D(x, y) the same in 2D; snap
tui::ease_out_cubic(t)  ease_out_expo(t)  math::lerp(a, b, t)  math::smoothstep(0.0, 1.0, t)   // easing; ease(t) is in-out cubic
tui::tint_cell(&mut f, x, y, bg, fg = c, alpha = 0.5)  tint_subcell(&mut f, 3.4, 1.7, bg)  hbar(&mut f, y, 2.25, 9.5, c)  vbar(&mut f, x, top, bottom, c)   // keep the text; eighths of a cell
let mut cur = tui::AnimatedCursor(); if let spot = tui::caret(&f) { tui::animated_cursor(&mut f, spot.box, spot.x, spot.y, &mut cur) }   // after an input or textarea
tui::rgb(r, g, b)  hex_rgb(0xEE6FF8)  hsv(hue, s, v)  blend(a, b, 0.3)  blend_oklab(a, b, 0.3)  color(n)  inset(r, n)  contains(r, x, y)  width(cp)  str_width(s)
let own h = tui::Terminal.headless(mut allocator, 40, 10)  feed(&mut h, "\x1b[A")  dump(&h, mut allocator)  output(&h)  set_size(&mut h, mut allocator, 80, 24)   // tests: no screen, the text, the bytes
tui::advance(&mut h, 1.0 / 60.0)   // a headless terminal's clock: the next frame's time and dt, with no sleep
// the terminal
let own t = tui::Terminal.open(mut persistent, inline_height = some(8)) orelse return   // 8 rows in place below the prompt, no alternate screen; close leaves the cursor below them
tui::Terminal.open(mut persistent, hover = true, focus_events = true, kitty_keys = true)  // mouse moves with no button (MouseKind.Move), Event.Focus(bool), kitty's disambiguated keys
let own t = tui::Terminal.open(mut persistent, held_keys = true) orelse return;  if tui::held(&f, tui::Key.W) { }   // keys down, for games: kitty's releases, else a timeout after presses and repeats; focus loss lets go
tui::cursor_shape(&mut f, tui::CursorShape.Bar, blink = true)   // this frame's cursor: Default Block Underline Bar; written when it changes, given back on close
tui::Style().underline(kind = tui::UnderlineStyle.Curly).underline_color(tui::RED)   // Single Double Curly Dotted Dashed: SGR 4:n; color SGR 58 (256 and 24-bit only)
tui::put(&mut f, x, y, "docs", style = tui::Style().underline().linked(&mut f, url))  // an OSC 8 hyperlink on those cells
tui::set_title(&mut f, "build: ok")  bell(&mut f)  set_clipboard(&mut f, mut allocator, text)   // OSC 2 (only when it changes), BEL, OSC 52; out with show
if tui::pending(&mut f) { }       // more input already waits: this frame's show will be skipped (catch_up)
let own h = tui::Terminal.headless(mut allocator, 40, 24, inline_height = some(5), catch_up = true)   // tests of inline UIs and of catch_up
// layout, panes, blocks, colored text
let r = tui::rows(&mut allocator, f.area, [tui::Size.Len(1), tui::Size.Max(20), tui::Size.Ratio(num = 1, den = 3)], flex = tui::Flex.Center)   // also Max Ratio; flex: Start Center End SpaceBetween SpaceAround
let panes = tui::split_pane(&mut f, r, &mut sp, dir = tui::SplitDir.Rows, min_size = 4)   // sp = tui::SplitState(ratio = 0.3); a divider the mouse drags; [2]Rect
let inner = tui::block(&mut f, r, title = "t", title_align = tui::Align.Center, footer = "1/3", footer_align = tui::Align.Right)
tui::block(&mut f, r, sides = collections::BitSet[tui::Side].of([tui::Side.Left]))   // only those sides: an accent bar; inner shrinks only there
let items = tui::spans_from_ansi(mut allocator, output, base = st)   // SGR colors into Spans, other escapes dropped; draw with tui::spans
tui::pager(&mut f, mut allocator, r, output, &mut sc, ansi = true)  log_view(&mut f, r, &log, &mut state, ansi = true)   // colored command output
// editing text
let mut ts = tui::TextareaState(mut persistent)       // per text area, where state lives: selection, sideways scroll, a 64 KB clipboard (clipboard = n)
tui::textarea(&mut f, mut allocator, r, &mut s, state = &mut ts)   // shift+keys, drag or shift+click select; ctrl+c / ctrl+x / ctrl+v; typing replaces the selection
if let text = ts.copied() { tui::set_clipboard(&mut f, mut allocator, text) }   // what this frame copied or cut, to the system clipboard (OSC 52)
tui::textarea(&mut f, mut allocator, r, &mut s, wrap = false, grow = mut persistent)   // one row per line, scrolled sideways; s grows instead of cutting text
tui::textarea_styled(&mut f, mut allocator, r, &mut s, state = &mut ts, { line, text => highlight(mut allocator, text) })   // spans per shown line (an Array[tui::Span])
// more widgets
let mut c = tui::Canvas(mut allocator, 20, 5, mode = tui::CanvasMode.HalfBlock)   // Braille (default, 2x4 dots a cell), HalfBlock (1x2, a color per dot), Quadrant (2x2)
tui::draw_shader(&mut f, r, { x, y, time => tui::rgb(x * 4, y * 8, int(time * 60.0) % 256) })   // a color per pixel, two pixels a cell (▀); no allocation
let img = tui::Image(rgba, w, h); tui::draw_image(&mut f, mut allocator, r, &img)   // fitted and centered; kitty: placeholder cells; iTerm2, sixel: painted over blank cells; else half blocks; use_image_protocol(&mut t, ImageProtocol.HalfBlocks)
let mut fl = tui::Filter(mut lasting, cap = 4096); mut fl.update(mut lasting, lines, query, budget_ms = 4.0)   // matches fl.count, fl.at(i); fl.done; narrows as the query grows, scans only lines added
tui::find_match(text, query, from = 0)  draw_matches(&mut f, r, text, query, style = s, hit = some(h))   // smart-case: exact once the query has a capital
let mut p = tui::Palette(mut allocator, cap = 256)    // set p.open = true to show it; p.query, p.list (a ListState)
if let i = tui::palette(&mut f, mut allocator, items, &mut p, title = "Go to", preview = notes) { }   // fuzzy picker; the item's index, once
if let i = tui::palette_preview(&mut f, mut allocator, items, &mut p, { r, item => tui::text(&mut f, r, describe(item)) }) { }   // you draw the preview pane
let mut stack = tui::ToastStack(mut allocator, cap = 8, room = 120); mut stack.push("Saved", os::now(), kind = tui::ToastKind.Success, life = 3.0)   // Info Success Warning Error; style = some(st)
tui::toast_stack(&mut f, area, &mut stack, os::now(), corner = tui::Corner.BottomRight)   // stacked one a row, newest in the corner; drops the old; how many show; stack.toast_count()  mut stack.clear_toasts()
tui::slider(&mut f, r, &mut volume, 0.0, 100.0, 5.0, big = 25.0)   // f64; ←→ hl step, shift / pgup pgdown big, home end, click and drag; true on change
tui::stepper(&mut f, mut allocator, r, &mut count, 0, 99, step = 1)   // [-] 12 [+]: int; click the buttons, ←→↑↓ - +, shift ×10, wheel
if let i = tui::breadcrumbs(&mut f, r, ["home", "docs", "tui.md"], sep = " › ") { }   // cut from the left with "…"; the part clicked
tui::status_bar(&mut f, r, [tui::span("NORMAL", style = s)], center = [tui::span(name)], right = [tui::span("1:1")])   // one row in style (the theme's selected); left wins, center only where it fits
let bodies = tui::accordion(&mut f, mut allocator, r, titles, &mut open, heights, &mut sel)   // open: []mut bool you own; the body rect of each section (h 0 when closed or cut)
```

Motion costs nothing at rest. A frame that calls `animate` makes the next one come on a steady tick, with no drift
and at once on input; a frame that does not call it waits for input again. `f.dt` is the time since the frame
before, at most 0.1 s, and 0 after a frame that did not animate, so a spring set moving by a key starts from where it
is. A `Spring` steps by the oscillator's exact solution, stable at any `dt`, and settles exactly on its target.
`show` writes a frame as one synchronized update (DEC mode 2026), and only the style changes between cells.
Blends need a 24-bit color under them: fill the background first. `animated_cursor` drops its trail on 16 colors and
reverses the cell with no colors.

Keys are `tui::Key` values.

- The named ones: `Enter`, `Tab`, `Up`, `PageDown`, `F5`.
- The letters: `Key.J` is j, and J is `Key.J` with `shift = true`.
- `Digit0` to `Digit9`, and every other printable ASCII character by name (`Question`, `Slash`, `Plus`).
- Other text comes from `typed`.

Behavior to know:

- An input edits a `String` in place, up to its capacity.
- An open popup (select's list, a menu) takes every event, even before the widgets drawn ahead of it, and covers
  what is drawn after it.
- A frame shows state as it was when each part was drawn. A key that is read after the part it changes was
  drawn needs `again(&mut f)`, or read it earlier.
- Colors fall back to what the terminal shows. `COLORTERM` and `TERM` decide 24-bit, 256 or 16 colors (`NO_COLOR`
  means none), and each color becomes the nearest one. `tui::use_colors(&mut t, tui::Colors.Ansi256)` overrides
  this; the choices are `Mono`, `Ansi16`, `Ansi256` and `Rgb`.
- Text draws by grapheme cluster. Combining marks stay with their base, and wide characters occupy two cells.
- An inline UI (`inline_height`) makes room with newlines below the prompt, which scroll the screen where they must,
  and moves relative to the row its cursor is on. What was on the screen stays in the scrollback. A resize redraws
  the rows in place; a terminal that reflows its lines on a narrower window can leave a copy of the old rows above.
  Mouse rows count from the inline UI's top, which the terminal reports (`CSI 6n`) after each full redraw; mouse
  events before that report, or outside the rows, are dropped.
- `catch_up` is on for `Terminal.open` and off for `Terminal.headless`. With it, a frame shown while more input
  already waits is not written (at most 8 in a row) and the screen keeps the frame before; the next frame draws over
  it. A frame that redraws the whole screen (the first, after a resize) is always written. A run of mouse moves or drags with the same button and modifiers comes as its last event. Wheel events are not
  merged: each still turns the wheel one step, but the frames between them are not written.
- `kitty_keys` pushes the kitty keyboard protocol's flag 1 (disambiguate) instead of flag 0; close pops it. Then
  shift+enter is `Key.Enter` with shift, ctrl+i is `Key.I` with ctrl (not `Tab`), ctrl+m is `Key.M` with ctrl (not
  `Enter`), esc comes at once, and the keypad's keys are the keys they stand for. Off, keys come as before.
- Close, exit and the fatal signals turn off every mode `open` turned on (mouse, hover, focus, kitty keys), give the
  cursor the terminal's own shape back if a frame changed it, and restore the title saved before the first
  `set_title` (`CSI 22;2t` / `CSI 23;2t`, where the terminal keeps a title stack).
- A style's underline kind, underline color and link go with its attributes: drawing replaces them in the cell.
  `Attr.Underline` alone is still SGR 4. The terminal keeps up to 255 link urls (16 KB); a link made when that is
  full is left out, and the next frame starts the table over. If older frames occupied slots, that redraw comes
  immediately. Links beyond what fits in a single frame stay plain.
- `set_title`, `bell` and `set_clipboard` go out with the frame's `show`, before its cells, also when catch_up skips
  the cells. `output(&h)` holds a headless frame's bytes from its `Frame` call to the next one.
- Cells are 20 bytes: the two buffers of a 512 by 256 terminal take 2.5 MB each.
- `Fill` and `Min` take the room the other sizes leave, so `flex` only places it when no `Fill` or `Min` is
  given. `Max(n)` gets n cells when there is room and is the first to give cells back when there is not; then
  the last parts shrink, as before. `Ratio(num, den)` is like `Percent`, clamped to 0..1, and 0 when den <= 0.
- `SpaceAround` is CSS's: the edges get half the space between two parts. `SpaceBetween` with one part puts
  it at the start.
- `split_pane` keeps a ratio, not a cell count, so the split keeps its proportions across a resize; only a drag
  or a key changes the ratio. The divider is focusable: arrows along the split move it a cell, shift+arrows a
  tenth of the room. Each pane keeps `min_size` cells while the room allows, past that the room is shared evenly.
- A block's title needs its top side and the footer its bottom side. A corner is drawn only where both sides
  meet; otherwise the edge runs to the end.
- `spans_from_ansi` resets (0, 39, 49) to `base`, not to the plain style. SGR 4:1 to 4:5 and 21 give the
  underline's kind, 58 and 59 its color. Text pieces are views into the input.
- `pager(ansi = true)` reads the whole text every frame (SGR state runs on across lines), as the plain pager
  wraps the whole text every frame. `log_view(ansi = true)` reads only the lines shown, each from `style`, and
  allocates nothing.
- A text area keeps its cursor, scroll and undo history in the terminal, for the focused widget only. What else it
  keeps (the selection, a mouse drag, the sideways scroll and the clipboard) lives in a `TextareaState` the program
  passes. Without one nothing can be selected, ctrl+c / ctrl+x / ctrl+v are left to the program, and with
  `wrap = false` the view is scrolled only as far as the cursor needs, each frame anew.
- ctrl+c and ctrl+x take the key only when something is selected, and ctrl+v only when the clipboard has text, so a
  program's own ctrl+c (quit) still works after a text area.
- ctrl+left / ctrl+right move by words (letters, digits, `_` and non-ASCII bytes), with shift they select;
  ctrl+backspace and ctrl+delete delete a word. ctrl+w and alt+backspace still delete back to a space.
- `grow` must be the lasting allocator the String was made in, never the frame's: the String grows through it (to
  twice its size or what is needed). Without it, text past the capacity is still cut.
- `textarea_styled` reads only the lengths of the spans' texts; bytes past them are plain. Its block runs for the
  lines with a row on screen, after this frame's edit, with the line's number from 0 and its text without the line
  break.
- A canvas's mode decides its dots: Braille 2 by 4 a cell, HalfBlock 1 by 2, Quadrant 2 by 2. Braille and
  Quadrant cells take the style of the last dot plotted in them; a HalfBlock dot keeps its own color (its
  style's fg), and a cell with two colors puts the bottom one in the background. `draw_canvas` writes cells
  directly and allocates nothing.
- A palette is a dialog: while it is open it takes every key and click, even before the widgets drawn ahead of
  it. Typed text and pastes go into its query; up, down, ctrl+p, ctrl+n, pgup, pgdown, home and end move; enter or
  a click picks, esc or a click outside closes. On a pick or close it empties the query and sets `open` to false.
- A ToastStack copies each toast's text into its own buffers (cap toasts of room bytes), so make it where it
  lasts. `toast_stack` drops the toasts whose life ran out and returns how many show; while it is above 0, draw
  frames with a wait so they go on time. When the stack is full, a push drops the oldest.
- An accordion keeps no state of its own: the program owns the open flags and the lit header (`sel`), and draws
  each body in the rect it gets back. Up and down (k, j) move the lit header, enter or space opens or closes it,
  and a click on a header does both.

## std/tui: images

`tui::Image(rgba, w, h)` wraps RGBA pixels, 4 bytes each, row after row. It keeps a view, so the pixels must outlast
it. It hashes the pixels to name the picture; `key = some(version)` names it by `w`, `h` and the key instead, with
no pass over the pixels (pass a new key after changing them in place). `tui::draw_image(&mut f, mut allocator, r,
&img)` draws it as large as fits in `r`, centered, with its shape kept, and returns the cells it covers.
`fit = ImageFit.Cover` fills `r` and cuts what overflows, `ImageFit.Stretch` fills it out of shape (in half blocks).
`tui::image_box(&t, r, &img, fit)` gives the cells `draw_image` would use, to lay out around it.
`tui::cell_size(&t)` is a cell's size in pixels as the terminal reports it, or `none` until it does; cells are
taken to be twice as high as wide until then.

- On kitty and ghostty (inside tmux too, with `allow-passthrough on`; never inside screen), with 24-bit color, the image goes to the terminal once, the first
  time it is drawn (as Base64 in `allocator`). After that each cell is a placeholder character, so the image moves,
  is cut and is covered like text, and a frame that shows it again writes nothing. The terminal keeps 64 images;
  one more deletes the oldest.
- On iTerm2 and WezTerm (iTerm2's inline images), and where the device attributes say sixel (foot, mlterm,
  Windows Terminal, xterm with sixel on), the image's cells are blank and `show` paints the picture over them: an
  uncompressed PNG, or sixels in a 6x6x6 color cube blended over the cells' background. It paints again only when
  the picture, its place or a cell under it changed, and writes its old cells again when it goes. It reads the
  pixels in `show`, so they must outlast it. Under a popup it is half blocks. Sixel waits for the cell size.
- Elsewhere it is half blocks, two pixels a cell, each the average of the pixels it covers. A part transparent
  pixel is blended over the cell's background color; over the terminal's own background, a pixel more than half
  transparent is left out. This allocates nothing.
- The first `draw_image` asks the terminal which images it draws (kitty's query, then the device attributes); a
  program that draws none sends no query. Until the answer, the protocol is the one `TERM` suggests.
- `tui::use_image_protocol(&mut t, p)` picks `ImageProtocol.Auto` (the default), `Kitty`, `ITerm2`, `Sixel` or
  `HalfBlocks` from the next frame on, and `tui::image_protocol(&t)` says which one draws. `use_graphics` and
  `uses_graphics` are the same for Kitty alone. An image wider or higher than 297 cells is cut.

## std/tui/extras

`std/tui/extras` (`import "std/tui/extras"`) holds the widgets most programs do without: a month calendar, big
letters and Markdown. They use only std/tui's public functions, so they are a model for widgets of your own.

```
let mut day = extras::CalendarState(time::Date.today())
if extras::calendar(&mut f, mut allocator, r, &mut day, time::Date.today()) { pick(day.sel) }   // true on enter
extras::big_text(&mut f, r, "12:45", scale = 2, align = tui::Align.Center)   // BIG_TEXT_H rows; big_text_width(s)
let lines = extras::markdown_lines(mut lasting, src, r.w)   // once per source and width
extras::draw_markdown(&mut f, r, lines, top = scroll)       // each frame: only the rows that show
```

- The calendar is 20 cells wide and up to 8 rows high, centered in `r`. With the focus, the arrows (h j k l) move a
  day or a week, pgup and pgdown a month, t goes to today; a click picks a day or turns the month.
  `monday_first = true` starts weeks on Monday.
- `big_text` with `gradient_end` shades from the style's foreground to that color across the text.
- `markdown_lines` knows headings, emphasis, strikethrough, code, links and autolinks, images (as alt text),
  quotes, nested lists, rules, tables with alignment, and fenced code, colored as code. Its spans point into `src`,
  so `src` must outlive the lines. Links go out as OSC 8 hyperlinks. `MarkdownStyle()` is the default look; change
  its fields to restyle.

## std/vecmath

Vectors, a 4x4 matrix and a quaternion for games and graphics. All are f32 and passed by value. Nothing
allocates. `use vecmath` after the import brings the names in bare, which reads best in code full of vectors.

```
let eye = Vec3(0.0, 2.0, 5.0)  Vec3.splat(1.0)  ZERO3 ONE3 AXIS_X AXIS_Y AXIS_Z   // also Vec2, Vec4, ZERO2, ONE4
(a + b) * 2.0   a - b   -a   a / 2.0   a == b       // by component; `set a += b` is for numbers: set a = a + b
dot(a, b)  length(a)  length_sq(a)  distance(a, b)  normalize(a)  lerp(a, b, 0.5)  mul(a, b)   // mul: by component
cross(a, b)  reflect(a, normal)                     // Vec3; on Vec2 cross is a number, and perp rotate angle from_angle
Vec4.from_xyz(point, 1.0)  xyz(v4)
let view = Mat4.look_at(eye, target, AXIS_Y)        // right-handed, the camera looks down -z; angles are radians
let view_proj = Mat4.perspective(fovy, aspect, near, far) * view      // a * b applies b first
gl::uniform_mat4(loc, &view_proj.elements)          // [16]f32, column-major: elements[(column * 4) + row]
Mat4.identity translation(v) scaling(v) rotation_x/y/z(angle) rotation(axis, angle) from_quat(q) compose(offset, q, factors)
Mat4.perspective_zero_one(...)  Mat4.ortho(left, right, bottom, top, near, far)  Mat4.from_columns(c0, c1, c2, c3)
m.transform(v4)  m.transform_point(p)  m.transform_direction(d)  m.project(p)   // project divides by w: clip space
m.transpose()  m.determinant()  m.inverse()         // inverse is ?Mat4: none when the determinant is 0
let spin = Quat.from_axis_angle(AXIS_Y, 0.5)        // also Quat.identity(), Quat.from_mat4(m), Quat(x, y, z, w)
spin.rotate(v)  a * b  conjugate(q)  normalize(q)  slerp(a, b, 0.5)       // a * b turns by b first
```

- A type has one `*`: a number for the vectors, a Mat4 for a Mat4, a Quat for a Quat. The other operations are
  named, as above.
- `Mat4.perspective` and `ortho` give OpenGL's depth range, -1 to 1. `perspective_zero_one` gives 0 to 1, for
  WebGPU, Vulkan, Metal and Direct3D.
- A zero-length vector normalizes to NaN. So does `look_at` when its direction runs straight along its up
  direction.
- The axis of `rotation` and `from_axis_angle` must be unit length.

## std/rand, std/math, std/math32, and the Array and Map helpers

`std/math32` provides the floating-point helpers and constants in `f32`, including `math32::lerp`,
`math32::PI` and `math32::EPSILON_F32`. Import `std/rand`, `std/math` or `std/math32` as needed. The Array and
Map helpers are in the prelude and are called on the value.

`math::rotl32`, `rotr32`, `rotl64` and `rotr64` rotate by a count modulo the word width. Negative counts
reverse direction. `bswap16`, `bswap32` and `bswap64` reverse byte order. `reverse_bits32` and
`reverse_bits64` reverse all the bits. `saturating_add_int`, `saturating_sub_int` and `saturating_mul_int`
clamp to the type's limits, as do the `_i32`, `_u32` and `_u64` forms.

```
let mut r = rand::Rng(42)          // seeded xoshiro256**, no global state; same seed, same numbers everywhere
rand::intn(&mut r, 10)  rand::range(&mut r, lo, hi)   // 0..n and lo..hi, no modulo bias; n <= 0 panics
rand::float(&mut r)  rand::float_range(&mut r, a, b)  rand::chance(&mut r, 0.25)  rand::normal(&mut r)
rand::shuffle(&mut r, &mut xs)  rand::pick(&mut r, xs)  rand::next_u64(&mut r)
rand::os_bytes(&mut key)            // the OS's random bytes (getentropy, BCryptGenRandom, crypto.getRandomValues): keys, UUIDs
let mut r2 = rand::Rng.from_os()        // a generator seeded from them, different every run
math::PI TAU EULER SQRT2 LN2 LN10 INF NEG_INF NAN MAX_INT MIN_INT MAX_I32 MIN_I32 MAX_U32 MAX_U64 MAX_F64 EPSILON_F64 ...
math::is_nan is_inf is_finite trunc sign lerp inv_lerp remap log10 cbrt deg_to_rad rad_to_deg approx_eq(a, b, eps)
math::wrap wrap_angle smoothstep gcd lcm ipow(overflow panics) is_pow2 next_pow2 div_floor mod_floor div_euclid mod_euclid
xs.index_of(x)  contains  reverse  equal  fill  compact  min_of  max_of  binary_search  is_sorted  sum   // use == and <
                                         // read: []T; reverse fill stable_sort: []mut T; compact: *mut Array[T]
mut xs.extend(mut allocator, ys)  mut xs.extend(mut allocator, m.values())   // anything with an iterator::iter: an Array, a [N]T, a slice or an Iter, as it is; grows as push does
mut jobs.extend_as(mut allocator, paths, { path => Job(path = path) })   // pushes what the block makes of each element; src as for extend
mut xs.remove_all(x)  mut xs.remove_where({ x => x < 0 })   // every match goes, the order stays; returns how many went. One copy only: index_of and remove_at
mut xs.remove_range(from, end)  mut xs.truncate(n)          // takes out from..end; keeps the first n. Plain elements, a range outside 0..len panics
xs.index_of_where({ x => x > 3 })  contains_where count_where equal_where compact_where min_by max_by is_sorted_by
binary_search(n, { i => a[i] >= x })   // Go's sort.Search: first i for which the block holds, else n
stable_sort(&mut a, mut allocator, { x, y => x.k < y.k })   // merge sort; sort and sort_by are not stable
for key in m.keys() { }  for value in m.values() { } // iterators, no allocation; see std/iterator
m.keys().into_array(mut allocator)  m.values().into_array(mut allocator) // retained Arrays in unsorted order
```

Generic functions are checked per element type. The ones that use `==` and `<` work for numbers, `Str`, and
types with `op::eq` or `op::cmp`; for other structs or custom orderings, use the `_where` and `_by` forms.
`E` is a type name, so Euler's number is `math::EULER`.

## std/os: folders and files

`std/os` folders and files. Errors: `FsError = NotFound | WriteFailed | DirFailed | OpFailed{op, path}`, and
`IoError` is the subset `NotFound | WriteFailed`. A '/' works as a separator on every OS.

```
os::read_dir(mut allocator, p) -> Array[DirEntry] | FsError   // DirEntry { name, is_dir }, sorted by bytes, no . or ..; a link is not a dir
os::exists(p)  os::is_dir(p)  os::is_file(p)    // links followed
os::rename(a, b)  os::remove_dir(p) (empty)  os::remove_all(mut allocator, p) (a tree, nothing there is fine, links not followed)
os::make_dir_all(p) -> Nothing | DirFailed     os::append_file(p, bytes)  os::copy_file(mut allocator, src, dst)
os::file_mode(p) -> int | FsError  os::chmod(p, 0o755) -> Nothing | FsError   // mode & 0o7777, link followed; Windows: 0o444 or 0o666 (+0o111 a folder), chmod only the owner write bit; wasm: 0o644, chmod fails
os::cwd(mut allocator) -> Str | FsError  os::abs_path(mut allocator, p) -> Str | FsError  os::chdir(p)  os::executable(mut allocator) -> Str | FsError  os::temp_dir(mut allocator) -> Str  os::home_dir(mut allocator) -> ?Str  os::getenv(mut allocator, name) -> ?Str  #alloc os::setenv(name, v) -> Nothing | FsError
os::is_terminal(fd) -> bool                     // 0 stdin, 1 stdout, 2 stderr; on Windows also turns on ANSI colors
let own f = os::File.open(p) orelse return   // File is own: os::close(own f) on every path, also the early returns
os::File.create(p)  os::File.open_append(p)                 // write (truncate), write at the end
os::read(&mut f, &mut buf) -> int | OpFailed   // buf: []mut u8, an Array, a [N]u8 or a slice; up to len(buf) bytes, nothing grows; 0 is the end
os::read_all(&mut f, mut allocator) -> Array[u8] | OpFailed   os::write(&mut f, data) -> Nothing | FsError       // data: []u8, a Str, a String, an Array[u8], a [N]u8 or a slice
os::seek(&mut f, off, os::Whence.Start | Current | End) -> int   os::tell(&f)  os::size(&f)   // int | FsError: a pipe cannot tell
os::close(own f) -> bool                             // false when closing failed (a write that did not land)
for line in os::lines(&mut f, mut allocator) { }                    // no \n or \r\n; valid inside the block only; panics on a read error
os::read_lines(&mut f, mut allocator, { line => println(line) }) orelse return   // hand the read error up
let own p = os::Pipe() orelse return    // Pipe { read, write }: two Files, after Go's os.Pipe; a thread may take one end
os::readable(&f) -> bool                             // a read returns at once: bytes there, writers gone, or an error; never waits, reads nothing
os::writable(&f) -> bool                             // a write of up to os::WRITE_ROOM bytes returns at once; always true on windows
os::pid() -> int                                     // this program's process id
```

A pipe's ends are not inherited by a program that std/process starts. On linux and macos, a write to a pipe
whose reader is gone is a `WriteFailed`, not the end of the program.

`readable` lets a main loop read what a child or a thread has written so far without blocking. It is needed
because the descriptor cannot be made non-blocking: `fcntl` is variadic, so no extern can call it.
`writable` is its other half: a loop hands a child at most `WRITE_ROOM` bytes per write while it says yes,
and keeps the rest for the next turn, so it never waits on a child that is itself waiting to be read.

The functions that make a file or a folder take `mode = os::Mode.X`, the permissions it is made with:
`File.create`, `File.create_new`, `File.open_append`, `write_file`, `write_file_atomic`, `append_file`,
`make_dir` and `make_dir_all`. It sets the bits in the same call that makes the file, like the third argument of Go's
`os.OpenFile`, so there is no moment when the file has wider permissions.

```
os::Mode.Default      // 0o644 files, 0o755 folders
os::Mode.Private      // 0o600 files, 0o700 folders
os::Mode.Executable   // 0o755
os::Mode.ReadOnly     // 0o444 files, 0o555 folders
os::Mode.Bits(0o640)  // any bits; os::Mode.Bits(os::file_mode(src) orelse return) copies another file's
let own lock = os::File.create_new(path, mode = os::Mode.Private) orelse return
```

- A file or folder that is already there keeps its permissions: truncating or appending changes nothing.
- `make_dir_all` gives the mode to every folder it makes, and leaves those already there alone.
  So `Mode.ReadOnly` fails when it has to make more than one folder: the first can't hold the next.
- On Unix the umask clears bits, as with `open(2)`.
- On Windows only the owner's write bit counts: without it the file is read-only. Folders ignore the mode.
- Under wasm the mode is ignored.

`write_file_atomic` replaces a file in one step: a reader sees the old file or all of the new one. It writes a new
file in the same folder, syncs it and renames it over `path`. A failure is a `WriteFailed` and leaves `path` as it was.

```
os::write_file_atomic(mut allocator, path, bytes) orelse return                              // Nothing | os::IoError
os::write_file_atomic(mut allocator, path, bytes, mode = os::Mode.Private) orelse return
```

- The new file gets the permissions of `mode`, less the umask on Unix, whatever the old file had. To replace a
  private file, pass `Mode.Private`: the default makes it `0o644`. A link at `path` is replaced, not followed.
- The folder is not synced, so after a power loss `path` can still hold the old file. On macOS the sync is `fsync`,
  not `F_FULLFSYNC`, so the drive may still hold the data in its cache. Under wasm there is no sync.
- On Windows a read-only file at `path` cannot be replaced.

A `TempDir` is a new folder with a random name, which only this user can enter on Unix. It is own: every path ends it
with `remove`, which deletes the tree, or `keep`, which leaves it and returns its path.

```
let own dir = os::TempDir.create(mut allocator, prefix = "build-") orelse return   // own TempDir | FsError; parent = some(folder)
let out = dir.join(mut allocator, "out.txt")                  // a path inside it; dir.path() is the folder
os::remove(own dir, mut allocator) orelse return              // Nothing | FsError; or let kept = os::keep(own dir)
```

The defaults are `prefix = "pomar-"` and the system's temp folder. The allocator must outlive the `TempDir`.

In a browser, files are an in-memory map.

- A folder must exist before a file goes in it (`make_dir`).
- `temp_dir(mut allocator)` is `/tmp`.
- `getenv` sees only what `setenv` set.
- `cwd` starts at `/`.
- Under wasm a `File` is held by the host, and its writes reach the file when it is closed.

## std/prop

`std/prop` (`import "std/prop"`, in a `_test` file): property tests. `prop::check` runs a body on many generated
inputs. The body draws its input from a `Tape` of random bytes and gives whether the property holds.

```
#alloc fn test_sort() {
    let mut arena = #alloc mem::Arena.create(mem::MB)
    prop::check(&mut arena, { mut tape, mut scratch =>          // scratch is emptied after every run
        let mut data = mut tape.bytes(mut scratch, 20)
        let before   = data.len()
        mut data.sort()
        data.is_sorted() and data.len() == before
    })
}
```

On a failure it shrinks the tape and panics with the shortest one it found, as hex. Pin that input with
`prop::replay(&mut arena, "0a1f", { mut tape, mut scratch => ... })`, with the same body.

```
mut tape.next_u8()  next_u64()  next_bool()  pick(limit)  range(low, high)       // 0..limit, low..high: the end is not included
mut tape.bytes(mut scratch, max_len)  ascii(mut scratch, max_len)  utf8(mut scratch, max_len)   // up to max_len bytes
prop::check(&mut arena, seed = 7, trials = 50, max_bytes = 64, { ... })          // the defaults: 1, 200, 256
let failure = prop::try_check(&mut arena, { ... })                               // ?prop::Failure: seed, trial, shrink_steps, replay_hex
let tape = prop::Tape.from_hex(mut allocator, "0a1f") orelse return              // Tape | BadReplay; to_hex writes it, used counts bytes read
```

- Every draw maps zero bytes to its simplest value, and a tape that has run out reads as zeros. So shrinking needs
  nothing from the body. The body must depend on its tape alone.
- The same seed makes the same tapes on every OS. Changing a body's draws changes what an old tape means.
- **A panic or a failed `assert` in the body ends the test at once:** nothing is shrunk and no tape is printed. Give
  `false` instead.
- `return` in the body leaves the function around it and skips the check. Put a body that needs it in its own function.
- Tests must be fast: lower `trials` for a slow body. Shrinking tries at most `prop::MAX_SHRINK_STEPS` (1000) tapes.

## std/path

`std/path` (after Go's `path/filepath`) works on a path as this OS writes it: use it for a path handed to or
taken from the OS. It is text only and touches no file.

- Under windows a separator is `\` or `/`, results use `\`, and a volume stays in front: a drive `C:` or a
  share `\\server\share`.
- Elsewhere `/` is the only separator, as in `std/slashpath`.
- The OS is a build constant, so the windows arms cost nothing.

```
path::SEPARATOR                        // "\" under windows, "/" elsewhere
path::clean(mut allocator, "C:/a//b/../c")            // C:\a\c under windows, C:/a/c elsewhere; clean(mut allocator, "C:") is "C:."
path::join(mut allocator, dir, "out.txt")  path::join_all(mut allocator, [root, "bin", name])   // join(mut allocator, "C:", "x") is "C:x", relative to that drive's folder
path::is_abs("C:\\x")                  // a volume and a separator: "\x" and "C:x" are not; elsewhere a leading /
path::volume_name(p)                   // "C:", "\\server\share" or ""
path::from_slash(mut allocator, p)  path::to_slash(mut allocator, p)   // '/' to and from the OS separator; p itself but under windows
path::base(p)  dir(mut allocator, p)  ext(p)  stem(p)  dir_and_file(p) -> Split { dir, file }   // ext with the dot; the volume kept in dir
os::abs_path(mut allocator, "src") orelse e { }       // the working folder and src, cleaned; Str | os::FsError
```

Results are either in the supplied allocator or parts of the argument.

## std/slashpath

`std/slashpath` (after Go's `path`) has the same functions on text that uses '/' on every OS: a URL, a git
path, a path inside an archive. Only '/' separates elements; a '\' is an ordinary character, and "C:/x" is
not absolute.

- `clean(mut allocator, p)`, `join(mut allocator, a, b)`, `join_all(mut allocator, parts: []Str)`
- `base(p)`, `dir(mut allocator, p)`, `ext(p)` (".gz", with the dot), `stem(p)` (the base without its ext)
- `is_abs(p)`, `dir_and_file(p) -> Split { dir, file }`
