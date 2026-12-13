Bindings to nothings/stb: image, image_write, truetype, rect_pack and vorbis (decode only). Import each as `vendor/stb/<name>`.
The C headers and LICENSE in `c/` are copied unchanged from commit 003501f6d7a8668ce8b6d875e34dd97ad0d5d5b5 (2026-10-22).
The `impl_*.c` files only define the IMPLEMENTATION macros. The .pmr files are hand-written.
To update, copy the new headers into `c/` from that repo at the new commit, then re-run `examples/vendor/stb.pmr`.

Install: nothing. The headers are vendored in `c/` and compiled with the program, so there is no apt, brew,
winget or choco package to add.
