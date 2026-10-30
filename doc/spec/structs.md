# Structs

```
struct Point { x: int, y: int }
own struct File { fd: int }
```

## 1. Rules

- A struct literal names every field. There are no field defaults, and
  no positional form: `Point(x = 1, y = 2)`, never `Point(1, 2)`. A literal
  uses call syntax; `{` only ever opens a block.
- Fields are visible wherever the struct is. There is no per-field
  visibility; a private struct is private as a whole.
- No embedding, no inheritance, no promotion. A shared part is a field:
  `struct Dog { animal: Animal, breed: Str }`, accessed as `dog.animal.name`.
  A function that works on the shared part takes `*Animal` and is called
  with `&dog.animal`.
- No tuples. A function that returns two things returns a struct, named or
  anonymous: `fn bounds(a: *Array(int)) -> struct { lo: int, hi: int }`,
  built with `struct(lo = 1, hi = 2)`.
- A struct with an own field is declared `own struct`, see the ownership
  chapter. A struct with a `*mut` field has the mutation chapter's
  "contains `*mut`" property.
- Layout is declaration order, with natural alignment. `#packed` on the
  declaration removes the padding, for FFI and file formats.
- Equality: `==` is not defined on structs. Write an `eq` function in the
  struct's module when it is needed; the dot-call rule finds it.

## 2. Copies

Copying a plain struct is a memcpy, always, whatever it contains. Copying
an own struct is impossible; it moves. `copy(x)` from the memory chapter is
the deep copy, and is the only thing that looks inside.

## 3. Anonymous structs

An anonymous struct type is written `struct { … }` where a type goes. Two
anonymous structs with the same fields in the same order are the same
type. They cannot be `own`, and cannot be matched by name in a union.

## 4. Fixed-size arrays

`[N]T` is `N` values of `T` stored inline, a plain value like a struct: it is
copied by assignment, passed and returned by value, and allocates nothing.
It works as a local, a field, a union payload, a static and a parameter.
`N` is an integer literal or an ALL_CAPS constant (a `static` that is an
integer literal, or another such constant), and must be greater than 0.
`[8][8]Cell` is 8 rows of 8 cells; a pointer is `*[32]u8`, taken with `&a`
and `&mut a` like any value.

```
let a = [3]int[1, 2, 3]            // the count must match exactly
let z = [64]int(fill = 0)          // every element set to the value
let g: [3]int = [4, 5, 6]          // an untyped list is a [3]int when [3]int is expected
let mut grid = [4][4]u8(fill = [0, 0, 0, 0])
set grid[2][1] = 7                 // needs let mut; bounds-checked, also in --release, like Array
for x in a { }                     // for i, x in a; for mut p in a gives *mut T
len(a)                             // a constant
```

Without an expected type `[1, 2, 3]` stays an `Array(int)`. Indexing is
checked against `N` in debug builds and unchecked in `--release`; a constant
index past the end is a compile error. Elements must not be own types. A
struct holding only numbers and `[N]T` of them is plain data: the arena depth
check skips it, while a `[N]Str` is checked element by element. There is no
`==` on arrays; write a function. Big arrays are locals on the machine stack:
keep them small, or put them in a `static` or a struct in an arena.

## 5. Errors

| Message                                   | Section |
|-------------------------------------------|---------|
| `Point literal is missing y`              | 1       |
| `Point has no field z`                    | 1       |
| `own field in plain struct`               | 1       |
| `a fixed array needs a length greater than 0` | 4   |
| `[3]int needs exactly 3 elements, got 2`  | 4       |
| `[2]File can't hold own type File`        | 4       |
| `index 3 is out of range for [3]int`      | 4       |
| `Point has no ==, write eq`               | 1       |
