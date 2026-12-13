OpenGL 1.0 - 4.6 core profile, generated from Khronos `gl.xml` (OpenGL-Registry commit 1cdd228e, Apache-2.0, see LICENSE).
`gen.py` writes `vendor/gl.pmr` and `loader.c`. `loader.c` has one `pomar_glFoo` wrapper per function, which looks the function up on its first call.
`base.pmr.part` and `helpers.pmr.part` are the hand-written parts, which `gen.py` pastes into `vendor/gl.pmr`.
To regenerate, run `python3 -I vendor/gl/gen.py`. It downloads and checks the pinned gl.xml, or you can pass it the path of one.
Under wasm32, the host serves the WebGL2 subset (GLES 3.0) through `rt/wasm/webgl.mjs`, and `loader.c` leaves those functions to it. Every other wrapper stops the program.

Install: nothing to build. `gl` calls the system OpenGL through `loader.c`. On Linux install the headers and
driver stub with apt `libgl-dev` (Mesa: `libgl1-mesa-dri`); macOS and Windows have OpenGL built in (no brew, winget or
choco package). The GL context itself comes from a window library: install `sdl3` or `raylib` (see their READMEs).
