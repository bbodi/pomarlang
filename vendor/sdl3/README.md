SDL3 bindings: module `vendor/sdl3`, for the system library `SDL3`, which is not vendored. They are bound against headers 3.4.2.
`python3 vendor/sdl3/gen.py` writes vendor/sdl3.pmr from the headers in /usr/include/SDL3 (or from `--include DIR`). It needs cc and pkg-config sdl3.
The safe layer is vendor/sdl3/helpers.pmr.part, which gen.py appends to the generated file.
skipped.txt lists the functions left out: those with callbacks, variadic arguments, or wchar_t and long types.

Install the library (`pomar build` links `-lSDL3`):
apt `libsdl3-dev` (Debian 13 / Ubuntu 25.04 and later), brew `sdl3`, MSYS2 `mingw-w64-x86_64-SDL3`, vcpkg `sdl3`.
winget and choco carry only the runtime or a dev zip: use one of the others for the headers.
