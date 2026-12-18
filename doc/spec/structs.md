# Structs

```
struct Point { x: int, y: int }
own struct File { fd: int }
```

## 1. Rules

- A struct literal names every field. There are no field defaults, and
  no positional literal: `Point(x = 1, y = 2)`. A literal
  uses call syntax; `{` only ever opens a block.
- `Point.with_fields(x = 1, y = 2)` is the same literal by its full name. Every struct has it.
- When its module declares a constructor, `fn Point(x: int, y: int) -> Point`, every `Point(...)` calls that
  function instead (functions, 3b), and `Point.with_fields(...)` is how its body builds the value. The call
  follows the constructor's parameters, never the order of the fields, so fields can be reordered without
  touching a caller. `Point(1, 2)` without a constructor is the error `a Point literal names every field`.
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
- Only `struct` fields have this rule. Enum variant payloads (`Welcome { id:
  int, nick: Str }`), error fields and the fields of an anonymous struct are
  always public, and `pub` on them is an error. Compiler-internal walks
  (`clone`, printing, debug pointer-store recording) do not look at visibility.
- No embedding, no inheritance, no promotion. A shared part is a field:
  `struct Dog { animal: Animal, breed: Str }`, accessed as `dog.animal.name`.
  A function that works on the shared part takes `*Animal` and is called
  with `&dog.animal`.
- No tuples. A function that returns two things returns a struct, named or
  anonymous: `fn bounds(a: []int) -> struct { lo: int, hi: int }`,
  built with `struct(lo = 1, hi = 2)`.
- A struct with an own field is declared `own struct`, see the ownership
  chapter. A struct with a `*mut` field has the mutation chapter's
  "contains `*mut`" property.
- Layout is declaration order, with natural alignment. `#packed` on the
  declaration removes the padding, for file formats and pointers to C data. The layout of a plain struct is C's, so it crosses the FFI by value (see the FFI chapter); a `#packed` one does not.
- Equality: `==` is not defined on a struct until its module declares
  `op::eq` (functions chapter, 3c); `a == b` then calls it, and the other
  operators work the same way through `op::add`, `op::cmp` and the rest.

## 2. Copies

Copying a plain struct is a memcpy, always, whatever it contains. Copying
an own struct is impossible; it moves. `clone(mut allocator, x)` from the memory chapter is
the deep copy, and is the only thing that looks inside.

## 3. Anonymous structs

An anonymous struct type is written `struct { … }` where a type goes. Two
anonymous structs with the same fields in the same order are the same
type. They cannot be `own`, and cannot be matched by name in an enum.

## 4. Fixed-size arrays

`[N]T` is `N` values of `T` stored inline, a plain value like a struct: it is
copied by assignment, passed and returned by value, and allocates nothing.
It works as a local, a field, an enum payload, a global and a parameter.
`N` is an integer literal or an ALL_CAPS constant: a global `let` whose
initializer is an integer literal, another such constant, or arithmetic on
those (`let VOLUME = WIDTH * HEIGHT * DEPTH`), here or in an imported module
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

A constant list such as `[1, 2, 3]` is static Array data, not a new list at each use, unless a fixed-array type is expected.
`[]` has no buffer, so it is not constant data: `let mut xs: Array[int] = []` is an empty Array that a push fills.
A list with run-time values is a fixed `[N]T` value; clone it into an allocator for an Array. Indexing is
checked against `N` in every build, `--release` too; a constant index past
the end is a compile error. Elements must not be own types. A
struct holding only numbers and `[N]T` of them has no pointers to record;
a `[N]Str` has its pointer stores recorded element by element in debug builds. There is no
`==` on arrays; write a function. Big arrays are locals on the machine stack:
keep them small, or put them in a global or a struct in an arena. A global
`[N]T` of numbers whose every element is a literal (or a negated one, or a
folded constant) is data in the program, read-only unless `#unsafe let mut`: it
costs nothing at startup and little to compile, so a generated table belongs
in one. Any other initializer runs before `main`.

`a.equal(b)` compares two arrays of plain elements.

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
| `Point has no ==, add #impl(op::eq)`            | 1       |
| `the length of a fixed array is an integer literal or an ALL_CAPS constant (a global let made of those)` | 4 |
