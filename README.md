# pomarlang

A small systems language with linear `own` types, call-site mutation marks,
arenas instead of a heap, and a compiler built for speed. The compiler is C99
with flat AST arrays and one checking walk per function, and it emits machine
code through [tinygen](https://github.com/bbodi/tinygen). It also targets
wasm32 through tinygen's C output.

```
fn main() {
    let mut xs = [5, 3, 9, 1]
    sort(&mut xs)
    for i, x in xs { println(i, ": ", x) }
}
```

## Build

```
make            # build/pomar and build/rt.o; tinygen is read from ~/dev/misc/tinygen
make wasm       # also the wasm32 runtime (needs clang with the wasm32 target)
make quick      # the fast suite, a few seconds: run this while developing
make test       # the full suite, minutes: only once, at the very end of a task
TINYGEN=/path/to/tinygen make
build.bat       # Windows, with Visual Studio's cl: build\pomar.exe and build\rt.o; tinygen is read from ..\tinygen
build.bat C:\path\to\tinygen
```

While working on a change, run `make quick` (test/quick.sh): every test/ok program, test/err
file, project and fmt check, in parallel, in a few seconds. The full suite, `make test`
(test/run.sh), adds release, wasm, web, tui, ABI and fuzz runs and takes minutes: run it once,
at the very end of a task, and when several agents work at once, leave it to the one that
coordinates them.

## Use

```
build/pomar build .                             # a project folder, no build file: like go build
build/pomar run file.pmr -- args
build/pomar build file.pmr -o prog
build/pomar check file.pmr
build/pomar check . --watch                     # check again on every save; Ctrl-C ends it
build/pomar test .                              # the tests: x_test.pmr beside x.pmr, fn test_name(); one process each, like go test
build/pomar test file.pmr --run name -v         # one module, tests matching name, with their output
build/pomar test core cameras/cam.pmr          # several folders or files, one summary
build/pomar check file.pmr --os windows         # the files for another OS: sys_windows.pmr instead of sys_linux.pmr
build/pomar build file.pmr --release            # optimised, through the C compiler at -O2; overflow and conversion checks stay
build/pomar build file.pmr --release --unchecked   # no overflow or conversion checks: + - * wrap, u8(x) truncates
build/pomar build file.pmr --cc=clang           # debug objects from a C compiler instead of tinygen
build/pomar build file.pmr --stack-trace        # panics print the call chain (default in debug, off in --release); free until a panic on native
build/pomar run file.pmr --target wasm          # runs under node
build/pomar build file.pmr --target web -o out/ # a page: out/index.html, pomar.js, file.wasm
build/pomar build file.pmr --target macos-arm64 # cross build with zig cc: linux-x64, linux-arm64, macos-x64, macos-arm64
build/pomar build file.pmr --quiet              # without the phase timings (shown only on a terminal; --time forces them)
build/pomar test . --timeout 30s                # a hung test is killed after 30s (default 10s)
build/pomar fmt .                               # format every .pmr under the folder in place; --check only lists them
build/pomar api std/os                          # a module's pub names: signature and first doc sentence each
build/pomar api std/os read_file                # one name, whole doc; `pomar api .` maps a whole project
```

To find a function, run `pomar api` before opening a file. Doc comments are short, one line where it fits,
with `panics:` and `cost:` lines last (doc/guide.md, Doc comments and pomar api).

## Read

- `doc/guide.md`: the language as implemented, as a cheat sheet; kept under 900 lines.
- `doc/std.md`: the standard library and vendor, module by module, with their idioms.
- `doc/spec/`: the design, chapter by chapter, with the reasons.
- `doc/architecture.md`: how the compiler is put together.
- `tools/pomarc/pomarc.pmr`: the compiler's front end as a library, for a language server in pomarlang.
- `tools/lsp/lsp.pmr`: the language server, built on it. Its header says how to build and run it.

## Examples

`examples/` holds 21 ports of the [Goose](https://github.com/aardappel/goose)
samples. Each prints exactly what the Goose version prints, on both targets.
Among them are a Mandelbrot renderer on a pool of threads (`23_mandelbrot_threads.pmr`), a
software-rendered block world (`30_mini_minecraft.pmr`) and a Doom renderer that plays E1M1 from the Freedoom WAD (`31_mini_doom.pmr`). The last two
play in an SDL2 window when run with no arguments; build them with
`--release` for a smooth frame rate.

```
examples/check.sh           # native
WASM=1 examples/check.sh    # wasm32 under node
```

The doom example needs `examples/data/freedoom1-e1m1.wad`, which is not in
the repository; copy it from the Goose samples.

## Speed

On a generated 50,000-line program, on a 24-core machine:

| Phase | Time |
|---|---|
| parse | 19 ms |
| check | 5 ms |
| code generation (tinygen, 8 threads) | 60 ms |
| link (mold) | 31 ms |
| **total, debug build** | **122 ms** |
| total, `--release` (C at -O2, 16 files in parallel) | 4.5 s |

`-j n` sets the number of code generator threads.
