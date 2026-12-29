# Defaults and trust boundaries

What pomar does when you say nothing, what that costs, and how to change it. Read it before a program takes input
from strangers or ships with `--release`. The guide has the forms; this page has the limits.

| Area | Default | Cost / risk | How to change |
|---|---|---|---|
| Map, Set | unseeded hash, same on every run | chosen keys can collide and make it slow | `collections::SecureMap` or `collections::BTreeMap` |
| Memory caps | fixed cap per arena and heap; debug runs past it with a warning | a full one panics in release | size it with `POMAR_MEMREPORT=1`; `try_` forms |
| Stale pointers | native debug traps recorded ones, fills dead bytes with `0xDD` | `--release` checks nothing and zeroes freed bytes | test in debug; clone what must outlive its source |
| `+ - *`, `u8(x)` | checked, in `--release` too | a branch per operation; a panic on bad input | `wrapping_*`, `#cast` for one; `--unchecked` for all |
| C heap | `std/net`, `std/tls` and `std/http` lookups, `std/tls` roots and identities, and native `std/fetch` requests use malloc | memory outside every cap and report | resolve and load once, at setup; end each request |
| TLS | 1.2 only, chain and host always verified | no 1.3, no revocation check | choose the roots; verification has no off switch |
| Stack trace | on in debug, off in `--release` | a release panic shows only its own line | `--stack-trace`, `--no-stack-trace` |
| Main stack | 256 MB in debug and with `--stack-trace` | plain `--release` has the OS's limit, often 8 MB | `--stack-trace`, `ulimit -s`, less recursion |
| Wasm | one thread, no sockets, no TLS | those calls fail or run in line | `std/fetch` for HTTP |

## Maps and hashing

The builtin `Map`, and `collections::Set` on top of it, hash with a fast function that has no secret. The same keys
give the same order on every run. Anyone who can choose the keys can compute colliding ones, and each lookup then
walks them all. **Do not key a `Map` or a `Set` by untrusted input.**

- `collections::SecureMap` hashes with SipHash-2-4 under a secret per map, taken from `rand::os_bytes`.
  `SecureMap.with_seed` fixes the secret, for tests only.
- `collections::BTreeMap` has no hash: O(log n) for any keys, and it iterates in key order.
- `json::decode` into a `Map[Str, V]` fills a builtin `Map` with the document's own keys. For untrusted JSON, decode
  into a struct, a `collections::SecureMap[Str, V]`, or a `collections::BTreeMap[Str, V]`.

## Memory and debug checks

Every arena and heap has a cap, and nothing grows past it in `--release`, `pomar test` or wasm: allocating in a full
one panics, and the `try_` forms report it instead. A native debug build goes on to `mem::SOFT_CAP` (4) times the cap
and prints a warning, so **a clean debug run does not prove that the caps are large enough**.

- **Native debug:** freeing or resetting memory turns the recorded pointers into it into traps, and a later use
  panics with the lines that stored and freed. Some copies are not recorded; those read `0xDD` bytes.
- **`--release`:** no recording and no traps. `free_all`, `temp_end` and a heap's `free` set the freed bytes to zero,
  so a stale pointer reads zeros, or new data once the memory is reused. A buffer that a container outgrew or freed
  in an arena keeps its old bytes until the arena is reset.
- **Resident memory:** `free_all` keeps the pages it touched. `free_all(release = true)` gives all but the first back to
  the OS, except on wasm. On macOS a stale pointer into them can read the old bytes until the OS takes the page.
- **Every build:** the compiler rejects pointers that escape their frame, own values that are not consumed, and a
  `for` body that visibly changes the container it iterates. A change through another pointer is not seen.
- Nothing checks for data races, or that a thread keeps to its own allocator.

`POMAR_MEMREPORT=1` makes a native debug build print the peak of each arena and heap it used, at a normal exit: not
after a panic, and not under `pomar test`. `--memtrace` logs every allocation with its call chain, in release too,
but not on wasm. Details: [memory](spec/memory.md).

## Arithmetic and conversions

Integer `+ - *` panic on overflow and `u8(x)` panics when `x` does not fit, with `--release` as without. A panic ends
the program, so check the range of outside numbers before you compute with them.

- One operation: `wrapping_add`, `wrapping_sub` and `wrapping_mul` wrap; `#cast(u8, x)` keeps the low bits.
- The whole program, std included: `--unchecked`. Sums wrap and `u8(x)` truncates, silently.
- Division by zero and out-of-range indexes on ordinary arrays and slices panic even with `--unchecked`.
- `#unsafe xs.unchecked()` or `#unsafe mut xs.unchecked()` borrows the buffer as an `UncheckedSlice`. Debug builds check its indexes.
  `--release` omits those bounds checks, so an invalid index can read or overwrite memory outside the buffer.

## C heap gaps in std

Pomar code allocates in arenas and heaps. These calls also use C's malloc, and are not marked `#alloc`:

- **`std/net`:** `getaddrinfo`, in `Conn.dial`, `Listener.listen` and `Address.resolve`. The result is freed, but the
  resolver's own state stays. Call `Address.resolve` once at setup, then `Conn.connect(mut allocator, &address)`,
  which makes no lookup.
- **`std/tls`:** the BearSSL state for `Roots` and `Identity`, kept until the program ends (load each once), and
  `getaddrinfo` via `tls::Conn.connect`, which dials by host name. Resolve once with `net::Address.resolve` and wrap
  a `net::Conn.connect` socket with `tls::Conn.client` to avoid the lookup; a connection's own state is in the
  allocator you pass.
- **`std/http`:** `http::Response.get`, `http::Response.post` and `http::Response.send` resolve the host through
  `net::Conn.dial` or `tls::Conn.connect`. For plain HTTP, resolve once and use `http::Response.send_to`.
- **`std/fetch`, native only:** each request keeps a copy of its method, URL, headers and body from `Request.send`
  (so `get` and `post` too) until `finish` or `abort`. Bound the body size and the number of open requests.

No cap, `POMAR_MEMREPORT` or `--memtrace` counts this memory. The full list is in [memory §10](spec/memory.md).

## TLS

`std/tls` is BearSSL, and `https://` in `std/http` goes through it.

- **TLS 1.2 only.** A server that speaks only 1.3 fails the handshake.
- **ECDHE only,** with ChaCha20-Poly1305 or AES-GCM. There is no CBC, 3DES or RSA key exchange.
- **A client always verifies** the certificate chain, its dates, and the host name or IP address. No option skips it.
  For a private CA, pass `tls::Roots.from_pem` to `tls::Conn.client`.
- **The environment is trusted.** `SSL_CERT_FILE` replaces the system's roots.
- **No revocation check,** neither OCSP nor CRL: a revoked certificate passes until it expires.
- **Not under wasm:** every call fails.

## Stack traces and limits

- A debug panic prints its call chain. `--no-stack-trace` turns that off, and `--stack-trace` turns it on for
  `--release`. Traces hold function names, paths and lines, so keep them out of answers to clients.
- Debug builds, and `--release --stack-trace`, get a 256 MB main stack. On Linux and macOS that is a raised soft
  limit, so a lower hard limit wins.
- Plain `--release` keeps the OS's stack. Overflow there is a segfault with no message, so bound recursion that
  follows input.
- A `thread::spawn` thread has 64 MB in every build. At most 63 run at once.

## Wasm and the web

- **One thread.** `thread::spawn` runs the function to its end before it returns. A channel operation that would
  wait panics with `deadlock`.
- **No raw sockets, TLS or child processes.** `std/net`, `std/tls`, `std/http` and `std/process` calls return errors.
  `std/fetch` works, under the page's own rules.
- **Files:** with `--target web`, `std/os` works on an in-memory map that is gone on reload. With `--target wasm`,
  node gives the program the real file system, with no sandbox.
- **Debug:** no pointer traps, only the `0xDD` fill.
