Bindings for raylib 6.2, a system library that is not vendored. `vendor/raylib.pmr` binds raylib.h.
`raymath.pmr` binds raymath.h through `raymath_glue.c`, because the header's functions are static inline.
To regenerate both from the installed headers, run `python3 vendor/raylib/gen.py [include-dir]` (the default is /usr/include). Linking needs `-lraylib`.

Install the library: apt `libraylib-dev`, brew `raylib`, MSYS2 `mingw-w64-x86_64-raylib`, vcpkg `raylib`,
choco `raylib`. The bindings follow raylib 6.2: an older package may miss functions, so check `raylib.h` first.
