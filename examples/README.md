# Pomar Examples

Run an example from this folder:

```sh
cd examples
pomar run 01_hello.pmr
```

Paths in the examples are relative to the current folder: `03`, `15`, `17`, `18`, `25` and `31` read
files under `data/`, and the image examples write their output files here. `check.sh` runs them from
this folder too.

Verify all regression-checked examples against `examples/expected/`:

```sh
examples/check.sh           # native
WASM=1 examples/check.sh    # wasm32 under node
```

## Starter Examples (`01`–`06`)

Short, idiomatic introductions to Pomar's core features:

| File | Topics |
|---|---|
| `01_hello.pmr` | Bindings, string interpolation, call-site `mut`, loops |
| `02_errors.pmr` | `error` sets, `T \| E`, `Nothing \| E`, `orelse return`, exhaustive matching |
| `03_arenas_and_own.pmr` | `#alloc` setup, `mem::Arena`, `temp_begin`/`temp_end`, linear `own` file handles |
| `04_json_cli.pmr` | Typed `json::decode[T]` and `json::encode` on structs |
| `05_concurrency.pmr` | `thread::spawn`, `Mutex`, `AtomicInt`, linear `own Thread` handles |
| `06_http_server.pmr` | Multi-threaded `http::serve[S]` with explicit shared state |

## Goose Ports (`07`–`31`)

21 ports of the [Goose](https://github.com/aardappel/goose) benchmark and showcase suite, matching
exact stdout on both native and wasm32. The numbers are the Goose samples' own, so the samples not
ported leave gaps (24, 26, 27, 29):

- **Algorithms & Data Structures:** `07_sieve.pmr`, `08_bignum.pmr`, `09_sorting.pmr`,
  `10_sudoku.pmr`, `11_maze.pmr`, `12_huffman.pmr`, `13_linked_list.pmr`, `14_bst.pmr`,
  `15_word_freq.pmr`, `16_records.pmr`
- **Interpreters & Parsers:** `17_calc.pmr`, `18_json.pmr`, `19_vm.pmr`, `25_serialize.pmr`
- **Graphics, Physics & Games:** `20_life.pmr`, `21_raytrace.pmr`, `22_image_filters.pmr`,
  `23_mandelbrot_threads.pmr`, `28_physics_boxes.pmr`, `30_mini_minecraft.pmr`, `31_mini_doom.pmr`

`30_mini_minecraft.pmr` and `31_mini_doom.pmr` open an interactive SDL3 window when run with no
arguments; build them with `--release` for a smooth frame rate. `31_mini_doom.pmr` requires
`examples/data/freedoom1-e1m1.wad`.

## Terminal UI (`examples/tui/`)

20 immediate-mode TUI applications built with `std/tui` (sharing `theme.pmr`):
`compose.pmr`, `editor.pmr`, `editor_anim.pmr`, `fire.pmr`, `fluid.pmr`, `forms.pmr`, `gallery.pmr`,
`globe.pmr`, `groceries.pmr`, `image.pmr`, `install.pmr`, `koi.pmr`, `logs.pmr`, `markdown.pmr`,
`ridgeline.pmr`, `shader.pmr`, `shooter.pmr`, `spinners.pmr`, `tasks.pmr`, `widgets.pmr`.

## C / Vendor Bindings (`examples/vendor/`)

Demos using the bundled `vendor/` bindings:
`gl.pmr` (OpenGL), `sdl3.pmr` (SDL3), `raylib.pmr` (raylib), and `stb.pmr` (stb_image).

The three windowed ones (`gl`, `sdl3`, `raylib`) quit by themselves with `-- --frames N`. `sh examples/vendor/check.sh` builds all four,
compares `stb.pmr` with `expected/stb.out`, and runs the windowed ones for 60 frames wherever their library is
installed and there is a display.

## The Browser (`examples/web_hello/`)

A project to copy for a web page whose program has JS of its own:

| Folder | Topics |
|---|---|
| `web_hello/` | `#js_source`, text both ways between pomar and JS, a click polled each frame with `std/web` |

Serve a `--target web` build over HTTP; opened as a `file://` page it shows a blank canvas, because the
browser will not fetch the wasm:

```sh
cd web_hello
pomar build . --target web -o site
python3 -m http.server -d site      # then open http://localhost:8000
```
