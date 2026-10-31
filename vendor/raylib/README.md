Bindings for raylib 6.2.0 (system library, not vendored): `vendor/raylib.pmr` is raylib.h, `raymath.pmr` is raymath.h through `raymath_glue.c` (its functions are static inline).
Regenerate both from the installed headers with `python3 vendor/raylib/gen.py [include-dir]` (default /usr/include); needs `-lraylib` at link time.
