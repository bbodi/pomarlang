# Strings and bytes

## 1. Types

| Type             | What it is                                            |
|------------------|-------------------------------------------------------|
| `u8`             | one byte                                              |
| `Str`            | a plain slice of bytes, UTF-8, pointer plus length    |
| `String(cap = n)` | a fixed-capacity byte builder in the current arena   |

`Str` is 16 bytes and copies freely. `String` is plain too, and converts to
`Str` by itself; pushing past `cap` panics like every container.

## 2. Literals

```
let s = "abc"          // Str
let b = c'a'           // u8, one ASCII byte
let bad = 'a'          // syntax error: write c'a' for a byte or "a" for a Str
```

`c'…'` must be one byte; `c'é'` is the error `not a single byte`. A code
point literal is a later addition, and so is a code point type.

Escapes in both: `\n \t \\ \" \' \xNN`.

## 3. Operations

No operator works on `Str` except indexing. Comparison, search, and
concatenation are functions, so a line that does string work says so.

```
s.len()                       // int, bytes
s[i]                          // u8, bounds-checked
s.eq(t)                       // bool, contents
s.slice(from, to)             // Str, bounds-checked, no copy
s.starts_with(t)
s.find(t)                     // ?int
(&mut buf).push_str(s)        // String
(&mut buf).push(c'x')
string::concat(a, b)          // a new String in the current arena
```

`s == t` is the error `Str has no ==, use eq`. `==` stays for numbers,
`bool`, bytes, and pointers.

## 4. Iteration

`for b in s` yields `u8`. `for cp in s.chars()` yields code points as
`u32`, decoding as it goes, and is the only place UTF-8 is interpreted.

## 5. Formatting

`fmt(pattern, args…)` builds a `String` in the current arena with `{}`
placeholders. Arguments are the builtin types and any struct with a `fmt`
function in its module, found with the dot-call rule.

## 6. Errors

| Message                                | Section |
|----------------------------------------|---------|
| `write c'a' for a byte or "a" for a Str` | 2     |
| `not a single byte`                    | 2       |
| `Str has no ==, use eq`                | 3       |
