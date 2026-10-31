OpenGL 1.0 - 4.6 core profile, generated from Khronos `gl.xml` (OpenGL-Registry commit 1cdd228e, Apache-2.0, see LICENSE).
`gen.py` writes `vendor/gl.pmr` and `loader.c` (one `pomar_glFoo` wrapper per function, looked up on first call); `base.pmr` and `helpers.pmr` are the hand-written parts.
Regenerate: `python3 -I vendor/gl/gen.py` (downloads and checks the pinned gl.xml, or pass a path to one).
Under wasm32, loader.c leaves the WebGL2 subset (GLES 3.0) to host imports, served by `rt/wasm/webgl.mjs`; the other wrappers stop the program.
