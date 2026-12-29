# Changelog

Pomar follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).
This file follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

## [0.2.0] - 2026-12-29

### Breaking changes

- **Use or discard return values explicitly.** The unused expression error
  from 0.1.3 (#5) now covers function calls too. To remove the last item
  and throw it away, write `let _ = mut xs.pop()`. To return a result,
  write `return f(x)`. Calls that return `Nothing` or `Never` can stand alone.
- **Wait until the loop ends to add or remove items.** In `for x in xs`,
  you can still update `xs[i]` or pass a mutable slice (`[]mut T`) to a
  function. You can't append to `xs`, replace it or overwrite a struct
  that contains it. This also applies to loops over slices, iterators and
  map views. A change immediately before `return` or an unlabelled `break`
  is allowed if the statement itself contains no `break` or `continue`.
- **Rename `grow` to `ensure_cap`** on `Array`, `String` and `Map`.
  `mut xs.ensure_cap(mut allocator, 100)` makes room for at least 100 items.
  If there's already enough room, it does nothing. A negative capacity
  still causes a panic.
- **Use `fetch_put` if you need the old value.** On `Map`, `SecureMap` and
  `BTreeMap`, `put` now returns nothing. `fetch_put` returns the previous
  value or `none` if the key is new. If your `Map` stores `own` values,
  use `fetch_put` and consume any value it returns.
- **Pass `loc` by name when calling `free_all`.** On `mem::Arena` and
  `heap::Heap`, the new `release: bool = false` parameter comes before
  `loc`. Change `mut a.free_all(loc)` to `mut a.free_all(loc = loc)`.
  If you pass `free_all` as a function, update its type too. Calls with
  no arguments still work.
- **Update custom JSON decoders.** In a `#impl(json::from_json)` hook,
  replace the `*json::Value` parameter with `r: *mut json::Reader`, keep
  `allocator: *mut mem::Allocator` and return `T | json::JsonError`.
  The hook must read one value. See the [examples](doc/std.md#stdjson).
  - For a string, use `json::from_json[Str](mut r, mut allocator)`.
  - For objects, call `json::expect_object`, then `json::next_key` for each
    key. Use `json::member[T]` in place of the removed `json::read[T]`.
    Skip unwanted fields with `json::skip_value` and check for missing
    fields with `json::required`.
  - For arrays, use `json::expect_array` and `json::next_item`.
    `json::size_hint` counts the remaining items.
  - If you need to read fields out of order, use
    `json::from_json[json::Value](mut r, mut allocator)` to build a tree
    for just that object, then look up fields with `get`.
- **`json::from_value[T]` can now report malformed JSON as well as type
  mismatches.** It converts the tree to text and decodes it again. Its
  return type changed from `T | json::Mismatch` to `T | json::JsonError`.
- **`json::decode` checks every value of a repeated key.** If `count` is
  an integer, `{"count":"bad","count":2}` now fails on `"bad"`. If all
  values are valid, the last one still wins. The decoder reports the
  first error it encounters, even if there's a syntax error later on.
- **Some types need explicit JSON hooks.** This includes standard library
  structs with private fields, such as `SlotMap`, `SlotKey` and `BitSet`.
  For generic types, a custom encoder disables automatic encoding for
  all type arguments. The same rule applies separately to decoders.
  For example, `SecureMap` and `BTreeMap` support JSON with `Str` keys.
  Using `int` keys now gives a compile error.
- **Invalid sizes and offsets now cause a panic.** `mem::Arena.create` and
  `heap::Heap.create` require a positive capacity. `mem::resize_bytes` rejects
  negative values for either size. `utf8::floor_boundary` rejects negative
  offsets as documented.

### Added

#### Command line

- `pomar check . --fix` applies straightforward fixes and checks them
  before saving. It edits each file once per pass even if several paths
  point to it. After 16 passes it tells you if you need to run it again.
- `pomar test . --failed` reruns just the tests that failed the last time
  you tested that path. `pomar test . --slowest N` lists the N slowest
  tests after the summary.
- `pomar audit` lists external functions, FFI directives, `#unsafe` and
  `#alloc` uses, and known calls to standard library functions that use
  the C heap. Use `--include-std` to scan the standard library too, or
  `--json` for machine-readable output.

#### Arrays and maps

- `let view = #unsafe xs.unchecked()` gives you an `UncheckedSlice`.
  If `xs` has three items, the last one is `view[2]`. Reading `view[3]`
  panics in a debug build. With `--release`, Pomar skips the check and
  may read past the end of the buffer. A write through a mutable view
  (`#unsafe mut xs.unchecked()`) can overwrite memory there. Ordinary
  arrays and slices still check every index in both builds.
- `std/collections` adds three maps. All three support formatting, which
  shows only the entries still in the map.
  - `BTreeMap[K, V]` keeps keys in sorted order. Lookups, insertions and
    removals take O(log n) time.
  - `SecureMap[K, V]` is for keys supplied by users. Each map gets a random
    key from the OS for SipHash-2-4. Use `collections::feed_key` to support
    a custom key type.
  - `SlotMap[T]` gives you a `SlotKey` when you insert a value. Once you
    remove that value, the key stops working, even if the map reuses the slot.
- `BTreeMap[Str, V]` and `SecureMap[Str, V]` can read and write JSON objects.
  Decoding a `SecureMap` generates a fresh key for hashing.

#### Files, data formats and testing

- `os::write_file_atomic` writes to a temporary file in the same directory,
  then renames it into place. Readers see either the old file or the
  complete new one.
- `os::TempDir.create` creates a temporary directory. Use `path` or `join`
  to find files in it. The compiler checks that you either remove the
  directory with `os::remove` or keep it with `os::keep`.
- `json::Writer.streaming` sends JSON to your `send` function in chunks
  of 64 KB by default. Even a single long string can span several chunks.
  Call `json::flush` to send the last chunk. If `send` fails, the writer
  stops and `flush` returns `false`.
- `json::peek` tells you what kind of value comes next without reading it.
  `json::finish` checks that only whitespace remains.
- `std/toml` reads, validates and writes TOML 1.0. You can look up nested
  values with dotted paths.
- `std/enc` converts bytes to and from hex and can write into a buffer
  you provide. `std/base64` supports both standard and URL-safe Base64,
  with or without padding.
- `std/prop` generates test inputs from a `Tape`. When a property returns
  `false`, `prop::check` tries smaller inputs and prints a hex string you
  can pass to `prop::replay` to reproduce the failure. Use `prop::try_check`
  to handle the failure yourself.

#### Math, hashing and cryptography

- `std/math` adds bit rotations, byte swaps, bit reversal and saturating
  integer arithmetic. Saturating addition, subtraction and multiplication
  stop at the smallest or largest value the type can hold.
- `std/hash` adds CRC-32C, FNV-1a, wyhash and SipHash.
- `std/crypto` adds SHA-256, HMAC-SHA256 and ChaCha20.

#### Memory and graphics

- `mut a.free_all(release = true)` returns all but the first page of an
  arena or heap to the OS. It keeps the reserved address range, capacity
  and usage statistics. On Wasm, the flag has no effect. The underlying
  functions are `mem::release_pages` and `rt_memory_release`.
- `gl::has_context()` in `vendor/gl` checks whether the current thread has
  an active OpenGL context. It returns `false` if OpenGL isn't installed.
  On Wasm it checks the page's WebGL2 context.

### Changed

- `json::decode[T]` now reads fields straight into a struct in any order.
  It skips unknown fields without allocating memory for their values.
  On the 2.2 MB `canada.json` benchmark, decoding took 23% less time and
  used 2.2 MB of arena memory, down from 13.1 MB. You can still build
  a tree with `json::Value.parse` when you need one.
- The [guide to Pomar's defaults](doc/defaults.md) explains what to check before
  accepting outside input or shipping a build. It covers hashing, memory
  and stack limits, the C heap, memory zeroing in release builds, arithmetic
  checks, TLS and Wasm.

### Fixed

- The compiler now accepts `#unsafe mut xs.f()` when `f` is an unsafe
  function that takes a mutable receiver.
- On Windows, `build.bat` now links `src\auditcmd.c` into `pomar.exe`.
- `gl::has_context()` now detects when a WebGL2 context becomes available,
  disappears or returns. It returns `false` if the page has transferred
  the canvas to an `OffscreenCanvas` and can no longer query it.
- At shutdown, `--memtrace` now scans only live, committed memory. It could
  read past the end of an empty heap or touch pages that
  `free_all(release = true)` had returned to Windows.

## [0.1.3] - 2026-12-25

### Changed

- Pomar now uses Tinygen `616ac59`. For multidimensional arrays, Tinygen
  uses `TYG_NONSTRING` only with GCC 15 or newer.

### Fixed

- Debug builds link again on Apple Silicon (#7). Tinygen now writes Mach-O
  section relocations in the order Apple's linker expects.
- The compiler now catches expressions like `a == b` or `a + b` on a line
  by themselves (#5). Pomar 0.1.2 silently discarded the result. Write
  `let _ = expr` to discard it on purpose. If you're splitting an expression
  across lines, put `-`, `&` or `*` at the end of the first line.

## [0.1.2] - 2026-12-18

### Fixed

- Linux release builds with GCC could fail with an undefined `main` when
  `ld.lld` was on `PATH` and mold was missing. Pomar now uses the default
  linker in that case (#3).
- Writing to a constant list through a struct field, a function result,
  a parameter or a pointer no longer crashes the program. The list lives
  in static memory, so later reads can see the change.
- Rebuilding the same sources now produces identical C and object files
  even on machines with different CPU counts (#4). Pomar uses the program
  size to choose how many files to generate and assigns functions to files
  before starting the worker threads.
- `[4]u8[65, 66, 67, 68].as_str()` now works and reads the bytes in place.
  The compiler rejects code that lets the string outlive a local array.
- Constant lists can now contain optional values.
  `let TABLE: Array[?int] = [some(3), none]` compiles.

## [0.1.1] - 2026-12-16

### Changed

- Native Linux and macOS builds can reuse the BearSSL and OpenGL loader
  object files in the release archives. Pomar builds them from source
  if they're missing or out of date. Set `POMAR_NO_PREBUILT=1` to force
  a source build. Cross-compilation, WebAssembly, MSVC, `--archive` and
  `--cc=<compiler>` always use the bundled sources.
- Pomar now compiles uncached `#c_source` files while it generates code.
  On Unix it starts the C compiler directly when possible and remembers
  which header searches came up empty.
- Pomar reuses directory and module lookups while loading a project and
  does less work checking for unused code and preparing to generate code.
  The language server refreshes those lookups on the next load.
- Large native Linux debug builds can use eight mold linker threads when
  the CPU affinity and the build's job limit allow it.
- The redesigned website includes new examples and installation instructions.
  You can read all the design topics on one page and compare Pomar with
  other languages in `why-not.txt`.
- The updated Tinygen backend checks when generated C can call a function
  directly and stops recording prototypes for functions it couldn't define.
  This affects `--release`, `--cc`, `--emit-c` and WebAssembly builds.

### Fixed

- If a code generation thread fails to start or join, Pomar stops the
  build before the linker can pick up stale files.
- Terminal color replies (`OSC 4`, `10`, `11` and `12`) no longer show up
  as key presses when a `std/tui` program takes back the terminal.
  Alt+`]` still works.
- On Unix, `pomar` uses `TMPDIR` and falls back to `/tmp` if it's unset
  or empty. It reports an error if the directory you chose is unusable
  and cleans up temporary build files after a failure.
- Corrected conflicting advice in the guide, standard library reference
  and language spec. Updated the compiler messages in `doc/spec/mutation.md`
  and the run commands in `examples/15_word_freq.pmr` and `examples/18_json.pmr`.

## [0.1.0] - 2026-12-13

Initial release.

[Unreleased]: https://github.com/bbodi/pomarlang/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/bbodi/pomarlang/compare/v0.1.3...v0.2.0
[0.1.3]: https://github.com/bbodi/pomarlang/compare/v0.1.2...v0.1.3
[0.1.2]: https://github.com/bbodi/pomarlang/compare/v0.1.1...v0.1.2
[0.1.1]: https://github.com/bbodi/pomarlang/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/bbodi/pomarlang/releases/tag/v0.1.0
