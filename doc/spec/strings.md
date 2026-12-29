# Strings and bytes

## 1. Types

| Type             | What it is                                            |
|------------------|-------------------------------------------------------|
| `u8`             | one byte                                              |
| `Str`            | a plain slice of bytes, UTF-8, pointer plus length    |
| `String`         | a fixed-capacity byte builder in an explicit allocator, `String.with_cap(mut allocator, n)` |

`Str` is a plain struct, `pub struct Str { ptr: *u8, len: int }`, declared in
`std/str.pmr`. That module is the prelude: every program loads it without an
import and `Str` is visible in every module, unqualified. The compiler takes
that declaration as the Str type, so literals, printing and the operations below
are built on it. Its fields are private (structs chapter): only `std/str.pmr` can open or
build a `Str` by field. Other modules read the pointer with `s.ptr()` and the length with
`s.len()`, and build one with the constructors of 3a.

`Str` is 16 bytes and copies freely. `String` is plain too, and converts to
`Str` by itself; `push` and `push_str` take an allocator and grow when full (`try_push`/`try_push_str` never allocate), or make room up front with `mut s.ensure_cap(mut allocator, cap)`. Both are bytes, so both also convert to
`[]u8` where a function reads bytes (`Str` never to `[]mut u8`, memory chapter, section 6); an
`Array[u8]` is the bytes that can be written, and a `Slice[u8]` a view of part of one.

## 2. Literals

```
let s = "abc"          // Str
let b = c'a'           // u8, one ASCII byte
let bad = 'a'          // syntax error: write c'a' for a byte or "a" for a Str
```

`c'…'` must be one byte; `c'é'` is the error `not a single byte`. A code
point literal is a later addition, and so is a code point type.

`"""…"""` is a raw string: no escapes, no `${`, and it may span lines. A carriage return right before
a newline is dropped, so a source file saved with CRLF line ends gives the same text. A newline right
after the opening quotes is dropped. When the closing `"""` stands alone on its line, the spaces and tabs before
it come off every line, and neither that last line nor the newline before it is text, as in Swift; a
string that should end with a newline ends with a blank line. A blank line may be shorter; a line with
text indented less is the error `this line is indented less than the closing """ of its raw string`.
Text on the opening line itself is kept as written. `pomar fmt` moves all the lines of such a string as
far as it moves the line the string starts on.

```
let help = """
    usage: borg [file]
      --agents    list the agents
    """                  // "usage: borg [file]\n  --agents    list the agents"
let file = """
    [global]

    """                  // "[global]\n"
```

Escapes in both: `\n \t \r \0 \\ \" \' \$ \xNN`. A string also takes `\uXXXX` and
`\UXXXXXXXX`, as Go writes them: the code point, stored as UTF-8. A surrogate or a value past
U+10FFFF is an error. In `c'…'` they must stay below 128, since it holds one byte.

### Interpolation and `#text`

```
let s = fmt(mut allocator, "hello ${name}, ${n + 1} left")
log::warn("retry ${i} of ${max}")
assert(ok, "got ${n} for ${name}")
println("took ${Fixed.from(ms, 1)}ms")

pub fn warn(message: #text) { eprintln("WARN ", message) }
```

An interpolated literal is a text template, accepted by output, `panic`, `assert`, `fmt`, Writers and `#text` parameters. Output writes its pieces directly. Assertions write their message only on failure; neither assertions nor panic need an allocator. To retain the resulting String, use `fmt` with an allocator. `let s = "hello ${name}"` is an error.

A `#text` parameter makes its function inline, like a `#block` parameter. It accepts an interpolated literal, Str or String and can only be forwarded to another text consumer. It cannot be stored, returned or compared.

`${expr}` accepts expressions including nested strings. Only `${` is special; `$1` and `$HOME` are ordinary text. Escape the dollar with a backslash to write a literal interpolation marker. Raw triple-quoted strings never interpolate. An empty expression or an unclosed interpolation is an error.

### Embedded files

```
let FONT = #embed("data/font.ttf")                     // Slice[u8], the file's bytes
let NOTE = Str.from_bytes(#embed("note.txt"))           // text is a Str over them
```

`#embed("path")` is a read-only `Slice[u8]` holding the bytes of a file, read at
compile time and stored in the program's read-only data like a literal. Text is
`Str.from_bytes(#embed("path"))`, which copies nothing. The argument must be a
string literal (`#embed takes a string literal path` otherwise). A relative path
starts at the folder of the `.pmr` file that holds the directive, `./` and `../`
included; an absolute path is used as is. A file that cannot be read is the error
`#embed cannot read <resolved path>` at the directive. Any byte is allowed, nul
and above 127 too. The slice is static and copies nothing; `clone(mut allocator, #embed(..))`
copies it into the supplied allocator like any other slice. Editing the file means recompiling the program.

## 3. Operations

The operators on `Str` are `==`, `!=`, `<`, `<=`, `>`, `>=` (byte-wise lexicographic). A `Str` is UTF-8, so it is not indexed or iterated
as such: `s.as_bytes()` is its bytes, a read-only `Slice[u8]` sharing them, and `s.chars()` its code
points. Search and concatenation are functions, so a line that does string work says so.

```
s.len()                       // int, bytes
s.as_bytes()                  // Slice[u8], no copy: s.as_bytes()[i], for b in s.as_bytes(); clone(mut allocator, s.as_bytes()) is an Array[u8]
for cp in s.chars() { }       // u32 code points; for at, cp in s.chars_indexed() gives the byte offset too
s.equal(t)                       // bool, contents
s.slice(from, to)             // Str, bounds-checked, no copy
s.starts_with(t)              // and index_of, trim, split, parse_int, ...: every text function is on Str, see doc/std.md
mut buf.push_str(mut allocator, s)  // String
mut buf.push(mut allocator, c'x')
fmt(mut allocator, "${a}${b}")      // a new String in the allocator
```

`s == t` is `equal`: the prelude declares `op::eq` for `Str` (functions chapter,
3c), and a `String` passes as a `Str`. `Str` ordering (`<`, `<=`, `>`, `>=`) compares
bytes lexicographically, as sorting does. A shorter equal prefix sorts first;
embedded zero bytes are ordinary bytes. A module may override ordering with `op::cmp`.

## 3a. Constructors

The functions in `std/str.pmr`, called as `Str.fn(args)` (functions chapter, 3b):

```
#unsafe Str.from_ptr(p, n)       // n bytes at p; nothing copied or checked, p must outlive the Str
Str.from_bytes(b)                // all of b, a Slice[u8] or an Array[u8], sharing the bytes; b.slice(i, j) for a part or a [N]u8
#unsafe Str.from_cstr(p, maxlen) // up to the first nul, reading at most maxlen bytes; a null p gives ""
```

`from_cstr` never reads past `maxlen`, but it trusts that `maxlen` bytes at
`p` can be read, so it carries the mark like `from_ptr`.

## 4. Iteration

`for b in s.as_bytes()` yields `u8` (bare `for b in s` is a compile error). Code points are `for cp in s.chars()`
(yielding `u32`, decoding as it goes; `for at, cp in s.chars_indexed()` includes the byte offset), and `std/unicode` gives them meaning
(letters, case, grapheme clusters). The language itself never interprets UTF-8.
`for part in split_byte(s, c',')` yields the pieces between a separator
byte, both ends included, as `Str` into `s`; `s.split(sep)` is an iterator; `s.split_collect(mut allocator, sep)` retains an Array of slices. `split_each` also takes a Str separator.

## 5. Formatting

`fmt(mut allocator, values…)` builds a `String` in its supplied allocator from its arguments, printed one after another
with nothing between them; `print`, `println` and `eprintln` write the same text to stdout or stderr,
`panic` makes it the message. A value is a number, `bool`, `Str`, `String`, a pointer (printed in hex),
a payload-less enum or error (its tag's name), or a struct or enum whose module declares `core::fmt`
(functions chapter, 3c):

```
println("x = ", x, " of ", n)              // x = 3 of 10
let s = fmt(mut allocator, "took ", Fixed.from(ms, 1), "ms")    // one digit after the point
println(Hex.from(id), " ", p)                    // 0xff 0x7ffd...: Hex.from(n) for any integer, a pointer by itself

struct V2 { x: f64, y: f64 }
pub #impl(core::fmt) fn format(v: V2, w: *mut Writer) {      // how a V2 prints
    put_str(mut w, "(")
    write(mut w, v.x)                       // any value that prints, as println would
    put_str(mut w, ", ")
    write(mut w, v.y)
    put_str(mut w, ")")
}
```

`Writer`, `put_str`, `write`, `Fixed` and `Hex` (`Fixed.from`, `Hex.from`) are the prelude's, visible everywhere. A `Writer` is where
text goes: a `String` being built by `fmt`, growing explicitly through its allocator, stdout, stderr, or a fixed buffer that truncates at its capacity.
An `core::fmt` writes into it with `put_str` and `write`, and may allocate only through an explicit allocator it receives. It must work without allocating when used by panic or assertion output. `std/time`'s
`Duration` prints itself as `1.52ms` so. A call takes at most 32 values.

A float prints with the fewest digits that read back as the same value, an `f32` with its own
(`0.1`, not the `0.100000001490116` of the `f64` it widens to). A whole number ends in `.0`. The
notation is decimal while the first digit's exponent is in -4..15 and `1.5e-07` or `1e+22` beyond, as
Python prints. `Fixed.from(x, 3)` gives fixed digits after the point instead.

## 6. Errors

| Message                                | Section |
|----------------------------------------|---------|
| `write c'a' for a byte or "a" for a Str` | 2     |
| `not a single byte`                    | 2       |
| `a Str is read-only: write into a copy made with clone(mut allocator, s.as_bytes())` | 3 |
| `from_ptr is unsafe, write #unsafe from_ptr(...)` | 3a |
| `from_cstr is unsafe, write #unsafe from_cstr(...)` | 3a |
| `Point cannot be formatted, write core::fmt(x, w: *mut Writer)` | 5 |
| `core::fmt for Point must be core::fmt(x: Point, w: *mut Writer) with no result` | 5 |
| `ptr is private to module str`     | 1       |
| `Str has private fields (ptr, len), build it with a function from its module` | 1 |
