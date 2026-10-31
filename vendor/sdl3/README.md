SDL3 bindings (module `vendor/sdl3`, system library `SDL3`, not vendored). Bound against headers 3.4.2.
Generated: `python3 vendor/sdl3/gen.py` writes vendor/sdl3.pmr from /usr/include/SDL3 (`--include DIR`); needs cc and pkg-config sdl3.
The safe layer is vendor/sdl3/helpers.pmr (appended); functions left out (callbacks, variadic, wchar_t/long) are in skipped.txt.
