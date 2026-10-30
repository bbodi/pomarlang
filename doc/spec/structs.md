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

## 4. Errors

| Message                                   | Section |
|-------------------------------------------|---------|
| `Point literal is missing y`              | 1       |
| `Point has no field z`                    | 1       |
| `own field in plain struct`               | 1       |
| `Point has no ==, write eq`               | 1       |
