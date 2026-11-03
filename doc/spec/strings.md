# Strings and bytes

## 1. Types

| Type             | What it is                                            |
|------------------|-------------------------------------------------------|
| `u8`             | one byte                                              |
| `Str`            | a plain slice of bytes, UTF-8, pointer plus length    |
| `String`         | a fixed-capacity byte builder in the current arena, `String.with_cap(n)` |

`Str` is a plain struct, `pub struct Str { ptr: *u8, len: int }`, declared in
`std/str.pmr`. That module is the prelude: every program loads it without an
import and `Str` is visible in every module, unqualified. The compiler takes
that declaration as the Str type, so literals, printing and the operations below
are built on it. Its fields are private (structs chapter): only `std/str.pmr` can open or
build a `Str` by field. Other modules read the pointer with `s.ptr()` and the length with
`s.len()`, and build one with the constructors of 3a.

`Str` is 16 bytes and copies freely. `String` is plain too, and converts to
`Str` by itself; pushing past `cap` panics like every container. Both are bytes, so both also convert to
`*[u8]` where a function reads bytes (`Str` never to `*mut [u8]`, memory chapter, section 4a); an
`Array(u8)` is the bytes that can be written, and a `Slice(u8)` a view of part of one.

## 2. Literals

```
let s = "abc"          // Str
let b = c'a'           // u8, one ASCII byte
let bad = 'a'          // syntax error: write c'a' for a byte or "a" for a Str
```

`c'…'` must be one byte; `c'é'` is the error `not a single byte`. A code
point literal is a later addition, and so is a code point type.

Escapes in both: `\n \t \r \0 \\ \" \' \$ \xNN`. A string also takes `\uXXXX` and
`\UXXXXXXXX`, as Go writes them: the code point, stored as UTF-8. A surrogate or a value past
U+10FFFF is an error. In `c'…'` they must stay below 128, since it holds one byte.

### Interpolation

```
let s = "hello ${name}, ${n + 1} left"      // String: fmt("hello ", name, ", ", n + 1, " left")
log::warn("retry ${i} of ${max}")            // anywhere a Str or String is wanted
assert(ok, "got ${n} for ${name}")           // built only when the assertion fails
println("took ${with_decimals(ms, 1)}ms")            // a print splices the pieces in: no String is built
```

`${expr}` in a `"..."` literal holds any expression, nested strings included; the literal is then
`fmt(...)` of its text pieces and expressions, a `String` in the current arena (section 5). Only
`${` is special: `$1`, `$HOME` and `$` alone are plain text, and `\${` writes the two characters. A raw
`"""..."""` string never interpolates. `${}` is the error `empty ${} in a string`; a `${` not closed on
its line is `a ${ in a string is not closed on its line`. `pomar fmt` leaves the inside of such a
literal as written.

### Embedded files

```
let FONT = #embed("data/font.ttf")      // Str, the file's bytes
let t = #embed("note.txt")              // allowed wherever a literal is, except as a format
```

`#embed("path")` is a `Str` holding the bytes of a file, read at compile time and
stored in the program's read-only data like a literal. The argument must be a
string literal (`#embed takes a string literal path` otherwise). A relative path
starts at the folder of the `.pmr` file that holds the directive, `./` and `../`
included; an absolute path is used as is. A file that cannot be read is the error
`#embed cannot read <resolved path>` at the directive. Any byte is allowed, nul
and above 127 too. The bytes are never a format string, so `{}` in a file is
data, and `println(#embed(..))` is the same error as any non-literal format. The
`Str` is static and copies nothing; `clone(s.as_bytes())` of it copies into the arena like
any other `Str`. Editing the file means recompiling the program.

## 3. Operations

No operator works on `Str` except `==` and `!=`. A `Str` is UTF-8, so it is not indexed or iterated
as such: `s.as_bytes()` is its bytes, a read-only `Slice(u8)` sharing them, and `s.chars()` its code
points. Ordering, search and concatenation are functions, so a line that does string work says so.

```
s.len()                       // int, bytes
s.as_bytes()                  // Slice(u8), no copy: s.as_bytes()[i], for b in s.as_bytes(); clone(s.as_bytes()) is an Array(u8)
for cp in s.chars() { }       // u32 code points; for at, cp in s.chars_indexed() gives the byte offset too
s.equal(t)                       // bool, contents
s.slice(from, to)             // Str, bounds-checked, no copy
s.starts_with(t)              // and index_of, trim, split, parse_int, ...: every text function is on Str, see doc/std.md
mut buf.push_str(s)        // String
mut buf.push(c'x')
string::concat(a, b)          // a new String in the current arena
```

`s == t` is `equal`: the prelude declares `op_eq` for `Str` (functions chapter,
3c), and a `String` passes as a `Str`. `Str` ordering (`<`, `<=`, `>`, `>=`) compares
bytes lexicographically, as sorting does. A shorter equal prefix sorts first;
embedded zero bytes are ordinary bytes. A module may override ordering with `op_cmp`.

## 3a. Constructors

The functions in `std/str.pmr`, called as `Str.fn(args)` (functions chapter, 3b):

```
#unsafe Str.from_ptr(p, n)       // n bytes at p; nothing copied or checked, p must outlive the Str
Str.from_bytes(b)                // all of b: an Array(u8), a [N]u8 or a slice of bytes, sharing them; b.slice(i, j) for a part
#unsafe Str.from_cstr(p, maxlen) // up to the first nul, reading at most maxlen bytes; a null p gives ""
```

`from_cstr` never reads past `maxlen`, but it trusts that `maxlen` bytes at
`p` can be read, so it carries the mark like `from_ptr`.

## 4. Iteration

`for b in s` yields `u8`. Code points are `std/utf8`'s: `for cp in utf8::chars(s)`
yields each as a `u32`, decoding as it goes, and `std/unicode` gives them meaning
(letters, case, grapheme clusters). The language itself never interprets UTF-8.
`for part in split_byte(s, c',')` yields the pieces between a separator
byte, both ends included, as `Str` into `s`; `s.split(sep)` gives an
`Array`, and `split_each` takes a `Str` separator.

## 5. Formatting

`fmt(values…)` builds a `String` in the current arena from its arguments, printed one after another
with nothing between them; `print`, `println` and `eprintln` write the same text to stdout or stderr,
`panic` makes it the message. A value is a number, `bool`, `Str`, `String`, a pointer (printed in hex),
a payload-less enum or error (its tag's name), or a struct or enum whose module declares `op_fmt`
(functions chapter, 3c):

```
println("x = ", x, " of ", n)              // x = 3 of 10
let s = fmt("took ", with_decimals(ms, 1), "ms")    // one digit after the point
println(as_hex(id), " ", p)                    // 0xff 0x7ffd...: as_hex(n) for any integer, a pointer by itself

struct V2 { x: f64, y: f64 }
pub fn op_fmt(v: V2, w: *mut Writer) {      // how a V2 prints
    put_str(mut w, "(")
    write(mut w, v.x)                       // any value that prints, as println would
    put_str(mut w, ", ")
    write(mut w, v.y)
    put_str(mut w, ")")
}
```

`Writer`, `put_str`, `write`, `with_decimals` and `as_hex` are the prelude's, visible everywhere. A `Writer` is where
text goes: a `String` being built by `fmt`, growing as needed in the current arena, or stdout or stderr.
An `op_fmt` writes into it with `put_str` and `write`, and may allocate or call `fmt` itself. `std/time`'s
`Duration` prints itself as `1.52ms` so. A call takes at most 32 values.

A float prints with the fewest digits that read back as the same value, an `f32` with its own
(`0.1`, not the `0.100000001490116` of the `f64` it widens to). A whole number ends in `.0`. The
notation is decimal while the first digit's exponent is in -4..15 and `1.5e-07` or `1e+22` beyond, as
Python prints. `with_decimals(x, 3)` gives fixed digits after the point instead.

## 6. Errors

| Message                                | Section |
|----------------------------------------|---------|
| `write c'a' for a byte or "a" for a Str` | 2     |
| `not a single byte`                    | 2       |
| `a Str is read-only: write into a copy made with bytes()` | 3 |
| `from_ptr is unsafe, write #unsafe from_ptr(...)` | 3a |
| `from_cstr is unsafe, write #unsafe from_cstr(...)` | 3a |
| `Point cannot be formatted, write op_fmt(x, w: *mut Writer)` | 5 |
| `op_fmt for Point must be op_fmt(x: Point, w: *mut Writer) with no result` | 5 |
| `ptr is private to module str`     | 1       |
| `Str has private fields (ptr, len), build it with a function from its module` | 1 |
