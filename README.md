# pomarlang

A small systems language with linear `own` types, call-site mutation marks,
explicit bounded arenas and heaps, and a compiler built for speed. The compiler is C99
with flat AST arrays and one checking walk per function, and it emits machine
code through [tinygen](https://github.com/bbodi/tinygen). It also targets
wasm32 through tinygen's C output.

- **Website & API Reference:** [bbodi.github.io/pomarlang](https://bbodi.github.io/pomarlang/)
- **License:** [zlib](LICENSE)

```pomar
fn main() {
    let mut xs = [4]int[5, 3, 9, 1]
    mut xs.sort()
    for i, x in xs { println(i, ": ", x) }
}
```

## Status

`v0.2.0` — early public release. The compiler, runtime, standard library, formatter, test runner,
and language server (`pomar-lsp`) are working and used daily across native Linux/macOS/Windows,
WebAssembly (`--target web`), and Android. Expect occasional breaking changes to `std/` APIs
before `1.0`. Known rough edges are tracked openly (for example, `std/net` `getaddrinfo` and
`std/tls` C state still use C `malloc` outside pomar arenas).

## Install

On Linux or macOS, from the latest GitHub release:

```sh
curl -fsSL https://raw.githubusercontent.com/bbodi/pomarlang/main/install.sh | sh
pomar doctor   # checks toolchain & runs a hello build
```

Or install a specific version or local archive:

```sh
sh install.sh 0.2.0                          # downloads v0.2.0 from GitHub releases
sh install.sh pomar-0.2.0-linux-x64.tar.gz   # into ~/.pomar/0.2.0, linked from ~/.local/bin
```

Programs link with the machine's C compiler, so `cc` must be installed:
`build-essential` on Debian and Ubuntu, `gcc` on Fedora, `xcode-select --install` on macOS.

An archive holds the prebuilt `bin/` and the full source, tinygen's included, so `make` inside it
rebuilds everything. `make dist` writes one for this machine into `dist/`. On Linux it builds with
`zig cc` against glibc 2.28, so the archive runs on distros from 2018 on. On macOS it targets
macOS 13 or newer. When the shipped `rt.o`
does not link on a machine, the compiler builds the runtime from `rt/rt.c` there once and retries.

## Build from source

Clone [tinygen](https://github.com/bbodi/tinygen) beside `pomarlang` (or pass `TINYGEN=/path/to/tinygen`):

```sh
git clone https://github.com/bbodi/tinygen ../tinygen
make            # build/pomar, build/rt.o and build/pomar-lsp
make quick      # the fast suite (~2s): run this while developing
make test       # the full suite (minutes): release, wasm, web, tui, ABI and fuzz
TINYGEN=/path/to/tinygen make
```

On Windows, with Visual Studio's `cl`:

```bat
build.bat                 :: build\pomar.exe, build\rt.o and build\pomar-lsp.exe (reads ..\tinygen)
build.bat C:\path\to\tinygen
```

While working on a change, run `make quick` (`test/quick.sh`): every `test/ok` program, `test/err`
file, project, and `fmt` check, in parallel, in a few seconds. The full suite, `make test`
(`test/run.sh`), adds release, wasm, web, TUI, ABI, and fuzz runs.

## Use

```sh
pomar build .                             # a project folder, no build file: like go build
pomar run file.pmr -- args
pomar build file.pmr -o prog
pomar check file.pmr
pomar check .                             # the whole project: every program, module and _test file under the folder,
                                          # skipping folders named testdata or starting with . or _
pomar check . --watch                     # check again on every save; Ctrl-C ends it
pomar check . --fix                       # rewrite what a warning has one safe answer for, then check
pomar audit .                             # list externs, FFI directives, #unsafe, #alloc and known C heap calls (--json, --include-std)
pomar test .                              # the tests: x_test.pmr beside x.pmr, fn test_name(); one process each, like go test
pomar test file.pmr --run name -v         # one module, tests matching name, with their output
pomar test . --failed                     # re-run only the tests that failed when this path was last tested
pomar test . --slowest 5                  # after the summary, list the 5 slowest tests
pomar test core cameras/cam.pmr           # several folders or files, one summary
pomar check file.pmr --os windows         # the files for another OS: sys_windows.pmr instead of sys_linux.pmr
pomar build file.pmr --release            # optimised, through the C compiler at -O2 (with LTO on Linux); overflow and conversion checks stay
pomar build file.pmr --release --unchecked   # no overflow or conversion checks: + - * wrap, u8(x) truncates
pomar build file.pmr --cc=clang           # debug objects from a C compiler instead of tinygen
pomar build file.pmr --stack-trace        # panics print the call chain (default in debug, off in --release); free until a panic on native
pomar build file.pmr --memtrace           # logs every allocation, free and reset with its call chain (POMAR_MEMTRACE=path; doc/spec/memory.md)
pomar run file.pmr                        # debug: arenas and heaps run past their caps; POMAR_MEMREPORT=1 prints what each reached at exit
pomar run file.pmr --target wasm          # runs under node; builds with clang and wasm-ld, or zig
pomar build file.pmr --target web -o out/ # a page: out/index.html, pomar.js, file.wasm
pomar build file.pmr --target macos-arm64 # cross build with zig cc: linux-x64, linux-arm64, macos-x64, macos-arm64, windows-x64
pomar build file.pmr --quiet              # without the phase timings (shown only on a terminal; --time forces them)
pomar test . --timeout 30s                # a hung test is killed after 30s (default 10s)
pomar fmt .                               # format every .pmr under the folder in place; --check only lists them
pomar api std/os                          # a module's pub names: signature and first doc sentence each
pomar api std/os read_file                # one name, whole doc; `pomar api .` maps a whole project
pomar api std File                        # find a type, with every function that makes, takes or returns it
```

To find a function, run `pomar api` before opening a file. Doc comments are short, one line where it fits,
with `panics:` and `cost:` lines last (`doc/guide.md`, *Doc comments and pomar api*).

## Editor & LSP

`pomar-lsp` is built alongside the compiler (`build/pomar-lsp`) and installed by `install.sh`.
It provides hover, go-to-definition, references, rename, completion, signature help, formatting,
inlay hints, quick fixes, test code lenses, and semantic tokens (no grammar needed).
It speaks LSP over stdin and stdout and needs no arguments (`--std`, `--version`, and `--help` are optional), so any editor with an LSP client can run it.

**Neovim** (`0.11+`):

```lua
vim.filetype.add({ extension = { pmr = "pomar" } })
vim.lsp.config("pomar", { cmd = { "pomar-lsp" }, filetypes = { "pomar" }, root_markers = { ".git" } })
vim.lsp.enable("pomar")

-- Optional: highlight every mutation in red and every arena/allocator in blue
vim.api.nvim_set_hl(0, "@lsp.mod.modification.pomar", { fg = "#ff5555" })
vim.api.nvim_set_hl(0, "@lsp.mod.memory.pomar",       { fg = "#5555ff" })
```

**Helix** (`~/.config/helix/languages.toml`):

```toml
[language-server.pomar-lsp]
command = "pomar-lsp"

[[language]]
name = "pomar"
scope = "source.pomar"
file-types = ["pmr"]
roots = [".git"]
comment-token = "//"
indent = { tab-width = 4, unit = "    " }
language-servers = ["pomar-lsp"]
```

**VS Code** has no pomar extension yet. `pomar-lsp` speaks LSP over stdin/stdout and needs no flags
(`--std dir` only when it cannot find the `std` folder beside the install). Install a generic LSP client
extension, for example Generic LSP Client (`llllvvuu.glspc`), and give it the command in `settings.json`:

```json
"glspc.server.command": "pomar-lsp",
"glspc.server.languageId": ["pomar"],
"files.associations": { "*.pmr": "pomar" }
```

Other generic clients take the same three facts: command `pomar-lsp`, no arguments, files `*.pmr`.
The semantic token colors then go in `settings.json`:

```json
"editor.semanticTokenColorCustomizations": {
    "rules": {
        "*.modification": "#ff5555",
        "*.memory": "#5555ff"
    }
}
```

## Read

- [tour/](tour/README.md): a 14-chapter runnable language tour, building one concept at a time.
- [doc/guide.md](doc/guide.md): the language as implemented, as a cheat sheet; kept under 1,000 lines.
- [doc/std.md](doc/std.md): the standard library and vendor bindings, module by module, with their idioms.
- [doc/defaults.md](doc/defaults.md): the defaults and trust boundaries: hashing, memory, overflow, TLS, stack, wasm.
- [doc/directives.md](doc/directives.md): every `#` directive, with where it may stand and an example.
- [doc/spec/](doc/spec/): the design, chapter by chapter, with the reasons.
- [doc/android.md](doc/android.md): building for Android phones and emulators.
- [doc/architecture.md](doc/architecture.md): how the compiler is put together.
- [AGENTS.md](AGENTS.md): for AI agents writing, porting, or cleaning up pomar code (kept under 160 lines).
- [CONTRIBUTING.md](CONTRIBUTING.md): building, testing, and how a pull request lands.
- [CHANGELOG.md](CHANGELOG.md): what each release changed.
- [tools/pomarc/pomarc.pmr](tools/pomarc/pomarc.pmr): the compiler's front end as a library, for tooling written in pomarlang.
- [tools/lsp/lsp.pmr](tools/lsp/lsp.pmr): the language server, built on `pomarc`.

## Examples

See [examples/README.md](examples/README.md) for the full index. Highlights:

- `examples/01_hello.pmr` – `06_http_server.pmr`: short, idiomatic introductions covering basics,
  `T | E` / `Nothing | E` error handling, `#alloc` arenas and linear `own` handles, `std/json` decode/encode,
  threads with `Mutex`, `AtomicInt` and linear `own Thread` handles, and `http::serve[S]`.
- `examples/07_sieve.pmr` – `31_mini_doom.pmr`: 21 ports of the [Goose](https://github.com/aardappel/goose)
  samples (including a multi-threaded Mandelbrot renderer, a software-rendered block world in
  `30_mini_minecraft.pmr`, and a Doom renderer in `31_mini_doom.pmr` that plays E1M1 from Freedoom).
  The numbers are the Goose samples' own, so the samples not ported leave gaps (24, 26, 27, 29).
- `examples/tui/`: 20 immediate-mode terminal UI demos using `std/tui` (plus shared `theme.pmr`).
- `examples/vendor/`: OpenGL, SDL3, raylib, and stb demos.
- `examples/web_hello/`: a `--target web` page whose program has JS of its own.

A `--target web` build must be served over HTTP; opened as a `file://` page it shows a blank canvas,
because the browser will not fetch the wasm:

```sh
cd examples/web_hello
pomar build . --target web -o site
python3 -m http.server -d site      # then open http://localhost:8000
```

```sh
examples/check.sh           # native
WASM=1 examples/check.sh    # wasm32 under node
```

The Doom example needs `examples/data/freedoom1-e1m1.wad`, which is not in the repository;
get Freedoom Phase 1 (`freedoom1.wad`, free licence) from <https://freedoom.github.io/download.html> or the
releases at <https://github.com/freedoom/freedoom/releases>, and save it under that name, or pass it with `--wad path/to/file.wad`
(`pomar run examples/31_mini_doom.pmr -- --wad path/to/file.wad`). Without the file the check
skips that example.

## Speed

On a generated 50,000-line program (`sh bench/run.sh`), on a 24-core Linux machine:

| Phase | Time |
|---|---|
| lex & parse | 14.2 ms |
| type, ownership & lint check | 14.3 ms |
| code generation (tinygen, parallel) | 9.6 ms |
| link (mold) | ~10 ms |
| **total, debug build** | **~48 ms** (~1.0M LOC/s) |
| total, `--release` (C at -O2, parallel) | ~4.5 s |

`-j n` sets the code generator threads and concurrent C compilers (raising the shard count when `n`
exceeds the node-based default of ~4,000 nodes per C file). On Linux with GCC `--release`, `-j 1`
uses a single LTO partition (`-flto-partition=one`) rather than parallel LTO (`-flto=auto` / `-flto=n`),
so its final binary differs from a default parallel build while remaining deterministic per `-j` value.

## License

Pomar is released under the [zlib license](LICENSE). Third-party code keeps its own license:

- `std/c/bearssl/`: BearSSL, MIT license ([std/c/bearssl/LICENSE.txt](std/c/bearssl/LICENSE.txt)).
- `std/unicode.pmr`: tables generated from the Unicode Character Database 16.0.0, Unicode License v3
  ([std/LICENSE-unicode.txt](std/LICENSE-unicode.txt)).
- `vendor/gl/`: generated from the Khronos OpenGL registry `gl.xml`, Apache License 2.0
  ([vendor/gl/LICENSE](vendor/gl/LICENSE)).
- `vendor/stb/c/`: stb headers, their license is in `vendor/stb/c/LICENSE`.
- `std/regex.pmr`: ported from mujs's regexp.c, ISC license (the notice is in the file).
- `website/wasm/fonts/`: Inter and JetBrains Mono, SIL Open Font License 1.1
  (`OFL-Inter.txt`, `OFL-JetBrainsMono.txt`).
