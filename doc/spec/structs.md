# Structs

```
struct Point { x: int, y: int }
own struct File { fd: int }
```

## 1. Rules

- A struct literal names every field. There are no field defaults, and
  no positional form: `Point(x = 1, y = 2)`, never `Point(1, 2)`. A literal
  uses call syntax; `{` only ever opens a block.
- Fields are private to the module that declares the struct, unless marked
  `pub`: `pub struct Ship { pub hp: int, name: Str }`. Outside the module `hp`
  reads and writes like any field (the mutation rules still apply), and `name`
  does not exist: reading it, writing it, `&s.name` and naming it in a literal
  are errors. Inside the declaring module every field is open. For a generic
  struct the module that declares the generic decides, wherever the instance
  is made.
- A literal from another module is allowed only when every field is `pub`;
  otherwise it is `Ship has private fields (name), build it with a function
  from its module`. A module that wants outsiders to make its struct gives
  them a function, as `Str.from_ptr` does for `Str`.
- Only `struct` fields have this rule. Union variant payloads (`Welcome { id:
  int, nick: Str }`), error fields and the fields of an anonymous struct are
  always public, and `pub` on them is an error. Compiler-internal walks
  (`copy`, printing, the arena depth check) do not look at visibility.
- No embedding, no inheritance, no promotion. A shared part is a field:
  `struct Dog { animal: Animal, breed: Str }`, accessed as `dog.animal.name`.
  A function that works on the shared part takes `*Animal` and is called
  with `&dog.animal`.
- No tuples. A function that returns two things returns a struct, named or
  anonymous: `fn bounds(a: *[int]) -> struct { lo: int, hi: int }`,
  built with `struct(lo = 1, hi = 2)`.
- A struct with an own field is declared `own struct`, see the ownership
  chapter. A struct with a `*mut` field has the mutation chapter's
  "contains `*mut`" property.
- Layout is declaration order, with natural alignment. `#packed` on the
  declaration removes the padding, for file formats and pointers to C data. The layout of a plain struct is C's, so it crosses the FFI by value (see the FFI chapter); a `#packed` one does not.
- Equality: `==` is not defined on a struct until its module declares
  `op_eq` (functions chapter, 3c); `a == b` then calls it, and the other
  operators work the same way through `op_add`, `op_cmp` and the rest.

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
`N` is an integer literal or an ALL_CAPS constant: a non-mut `static` whose
initializer is an integer literal, another such constant, or arithmetic on
those (`static VOLUME = WIDTH * HEIGHT * DEPTH`), here or in an imported module
(`[world::CHUNK]u8`), and must be greater than 0. The count is written as one
name or number; `[WIDTH * 2]u8` is not a type, name the product.
`[8][8]Cell` is 8 rows of 8 cells; a pointer is `*[32]u8`, taken with `&a`
and `&mut a` like any value.

```
let a = [3]int[1, 2, 3]            // the count must match exactly
let z = [64]int(fill = 0)          // every element set to the value
let g: [3]int = [4, 5, 6]          // an untyped list is a [3]int when [3]int is expected
let mut grid = [4][4]u8(fill = [0, 0, 0, 0])
set grid[2][1] = 7                 // needs let mut; bounds-checked, also in --release, like Array
for x in a { }                     // for i, x in a; for mut p in &mut a gives *mut T
len(a)                             // a constant
```

Without an expected type `[1, 2, 3]` stays an `Array(int)`. Indexing is
checked against `N` in debug builds and unchecked in `--release`; a constant
index past the end is a compile error. Elements must not be own types. A
struct holding only numbers and `[N]T` of them is plain data: the arena depth
check skips it, while a `[N]Str` is checked element by element. There is no
`==` on arrays; write a function. Big arrays are locals on the machine stack:
keep them small, or put them in a `static` or a struct in an arena. A `static`
`[N]T` of numbers whose every element is a literal (or a negated one, or a
folded constant) is data in the program, read-only unless `static mut`: it
costs nothing at startup and little to compile, so a generated table belongs
in one. Any other initializer runs before `main`.

`slices::equal(a, b)` compares two of plain elements.

## 5. Errors

| Message                                   | Section |
|-------------------------------------------|---------|
| `Point literal is missing y`              | 1       |
| `Point has no field z`                    | 1       |
| `name is private to module ships`         | 1       |
| `Ship has private fields (name), build it with a function from its module` | 1 |
| `pub on a field is only for struct declarations, ...` | 1 |
| `own field in plain struct`               | 1       |
| `a fixed array needs a length greater than 0` | 4   |
| `[3]int needs exactly 3 elements, got 2`  | 4       |
| `[2]File can't hold own type File`        | 4       |
| `index 3 is out of range for [3]int`      | 4       |
| `Point has no ==, write op_eq`            | 1       |
| `the length of a fixed array is an integer literal or an ALL_CAPS constant (a static made of those)` | 4 |
