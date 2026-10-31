Bindings to nothings/stb: image, image_write, truetype, rect_pack, vorbis (decode). Import as `vendor/stb/<name>`.
Pinned to commit 003501f6d7a8668ce8b6d875e34dd97ad0d5d5b5 (2026-10-22); the headers and LICENSE in `c/` are copied unchanged.
To update: replace the files in `c/` from that repo at the new commit and re-run `examples/vendor/stb.pmr`. The `impl_*.c` files only define the IMPLEMENTATION macros. The .pmr files are hand-written.
