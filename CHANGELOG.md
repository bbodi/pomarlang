# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.1.1] - 2026-12-16

### Changed

- **Performance:** Native builds can reuse prebuilt BearSSL and OpenGL loader
  objects shipped in the Linux and macOS archives. Pomar compiles the bundled
  sources if the prebuilt files are missing or fail a timestamp check. Set
  `POMAR_NO_PREBUILT=1` to force a source build.
  Cross-compilation, WebAssembly, MSVC, `--archive`, and `--cc=<compiler>` use
  the sources directly.
- **Performance:** Uncached `#c_source` files compile alongside Pomar code
  generation. On Unix, Pomar starts the C compiler directly when possible. It
  also caches failed header lookups so files that share headers do less
  filesystem work.
- **Performance:** Pomar does less work loading modules, checking for unused
  code, and preparing for code generation. Directory and module lookups are
  reused within each load, and the language server refreshes them on the next
  load.
- **Performance:** Large native Linux debug builds can use eight mold linker
  threads when CPU affinity and the build's job limit allow it.
- **Website:** The project website has a new look and revised text, including
  the design examples and install instructions. You can show all design topics
  on one page and read the language comparisons in the linked `why-not.txt`.
- **Backend / Tinygen:** Pomar builds with a newer Tinygen. Its C output, used
  by `--release`, `--cc`, `--emit-c` and WebAssembly builds, no longer records
  a function's prototype when its definition fails, and it checks more carefully
  whether a call can name the function directly. Pomar syntax and commands do
  not change.

### Fixed

- **Compiler:** Builds stop before linking if a code generation thread fails to
  start or cannot be joined, so stale build files cannot be linked in its place.
- **std/tui:** `std/tui` programs ignore terminal color replies (`OSC 4`, `10`,
  `11` and `12`) that arrive after the program takes the terminal back. They no
  longer appear as key presses. Alt+`]` still works as a key.
- **CLI / Unix:** On Unix, `pomar` now respects `TMPDIR` (falling back to `/tmp`
  when unset or empty, and reporting an error when an explicit `TMPDIR` is
  unusable) and cleans up temporary build files on failure.
- **Docs:** Fixed contradictions between `doc/guide.md`, `doc/std.md`, and
  `doc/spec/`, aligned quoted compiler errors in `doc/spec/mutation.md`, and
  fixed `Run:` commands in `examples/15_word_freq.pmr` and `examples/18_json.pmr`.

## [0.1.0] - 2026-12-13

Initial release.

[Unreleased]: https://github.com/bbodi/pomarlang/compare/v0.1.1...HEAD
[0.1.1]: https://github.com/bbodi/pomarlang/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/bbodi/pomarlang/releases/tag/v0.1.0
