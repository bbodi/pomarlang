# Enums

An enum is a tagged value: one of a fixed set of named variants, each with
its own payload. Variants are identified by their tag, never by their payload
type, so two variants may share a type and enums may nest freely.

## 1. Declaration

```
enum Packet {
    Empty                              // no payload
    Ping: int                          // one payload, read as p.value
    Welcome { id: int, nick: ?Str }    // inline struct payload
    Data { bytes: Array(u8) }          // own payload
}
```

Every tag declares a type named `Packet.Tag`. `Packet.Welcome` is a struct
with fields `id` and `nick`, `Packet.Ping` wraps an `int` in a field named
`value`, `Packet.Empty` has no fields. These types can be used anywhere a
type can: parameters, fields, locals.

An enum is own if any payload is own, and must then be declared
`own enum`. The error otherwise is `own payload in plain enum`.

The intrinsic `Maybe(T)` is the enum `{ some: T, none }`. `?T` is sugar for
it: both spellings are the same type. Its
its values `some(x)` and `none` need no prefix. `x == none` and `x != none` test
presence (also with `none` on the left), without comparing payloads. Two optional
values cannot be compared directly.

## 2. The root type is always written

The variant's root type appears at every use. There is no bare `Welcome`,
and no import that makes tags visible on their own.

```
let a = Packet.Empty
let b = Packet.Ping(42)
let c = Packet.Welcome(id = 7, nick = none)
```

A value of a variant type converts to its enum with nothing written,
because the tag is part of the type:

```
fn make_welcome(id: int) -> Packet.Welcome { return Packet.Welcome(id = id, nick = none) }
let p: Packet = make_welcome(1)
```

Where no type is expected, a variant value has the type of its enum:
`let d = Dir.North` declares `d: Dir`, and `[Event.Key(1), Event.Quit]` is an
`Array(Event)`. Payload-less enums compare with `==`.

A plain `int` does not convert to `Packet`, `Packet.Ping(42)` is required.
The one exception is `?T`: `let n: ?int = 5` converts, there is nothing to
confuse.

## 3. Matching

`if x as Type.{ … }` matches every variant. The matched name is narrowed to
the variant type inside each branch.

```
fn describe(p: Packet) -> Str {
    if p as Packet.{
        Empty   { "empty" }
        Ping    { fmt("ping ", p.value) }          // p: Packet.Ping
        Welcome { fmt("hi ", p.id) }               // p: Packet.Welcome
        Data    { fmt(len(p.bytes), " bytes") }    // p: Packet.Data
    }
}
```

The match is exhaustive: a missing tag is the error `Packet.Data not
handled`. `else` covers every tag not listed. A branch requires a brace-delimited block; `then` is not allowed in match arms. The
match is an expression when every block ends in a value.

Testing one tag:

```
if p as Packet.Welcome {
    log(p.id)
} else {
    log("not a welcome")
}
```

Only a local name narrows: a `let`, a by-value parameter, or a binding of
`for`, `if let` or an arm, holding the enum itself. Nothing else can change it
behind the match's back. A field, an element, a global and anything reached
through a pointer, a pointer local or parameter included, do not narrow:
reaching into the payload is the error ``o.kind is a field; narrowing works on
a local: write let k = o.kind, then if k as Kind.Mesh { ... } (set o.kind = k
to write it back)``. A copy and a write-back do it:

```
fn rename(p: *mut Packet, nick: Str) {
    let mut k = *p
    if k as Packet.Welcome {
        set k.nick = nick
        set *p = k
    }
}
```

Inside the branch the name has the variant's type, so a write to it stores
that variant only: `set k = Packet.Ping(1)` there is a type error. A `let mut`
does not narrow when a pointer into it is kept anywhere in the function (stored
in a binding or a struct, or passed beside a block to a call), since a write
through it could change the variant: ``k is let mut and a pointer into it is
kept (line 7)``.

An own enum cannot be copied out. It moves into a local with
`mem::replace`, leaving another variant behind, is matched with `if own`, and
goes back the same way:

```
let own s = mem::replace(&mut c.stream, own Stream.Taken)
if own s as Stream.{
    Plain { net::write(&mut s.value, data); put_back(mut c, own s) }
    ...
}
```

On plain values, `if x == { … }` picks the first case whose value equals `x`:

```
fn kind(ch: u8) -> Str {
    if ch == {
        c'+', c'-'                     { "op" }
        c'0'..=c'9'                    { "digit" }
        c'a'..=c'z', c'A'..=c'Z', c'_' { "name" }
        else                           { "other" }
    }
}
```

A case is a literal, an `ALL_CAPS` constant, a payload-free variant or a range of them (`a..b` leaves `b`
out, `a..=b` takes it); a variable is an error, since an `if` says that better. The cases compare with `==` (a
range with `>=` and `<` or `<=`), top to bottom; the same literal twice is an error, and `else` goes last. It
may be left out when the cases cover every value, `true` and `false`, or every variant of an enum without payloads;
for any other type it is required, and a missing variant is named: `Green, Blue missing`. `x` is read once: a call is evaluated before the first case. In
a value position (`let k = if x == { … }`) `x` must be a name or a field path.

## 4. Consuming an own enum

`own` on the matched value means the match consumes it. Every branch then
owns its payload and must consume it. Variants with nothing own inside have
nothing to do.

```
fn drop_packet(own p: Packet) {
    if own p as Packet.{
        Data { consume(own p.bytes) }
        else {}
    }
}
```

Without `own`, a match on an own value borrows: the branches may read the
payload and consume nothing. The ownership chapter has the path rules.

## 5. Nesting

An enum inside an enum is a payload like any other. Each level has its own
tags, so nothing collides.

```
enum Event { Net: Packet, Key: int, Quit }

if ev as Event.{
    Net  { let p = ev.value; if p as Packet.{ Ping { pong(p.value) }, else {} } }
    Key  { handle_key(ev.value) }
    Quit { return }
}
```

`??int` works the same way: `none` is the outer tag when the expected type
is `??int`, `some(none)` the inner one.

## 6. Layout

A tag followed by the largest payload. Tags are numbered in declaration
order and sized to fit. No pointers, no heap. `?T` for a pointer payload may
use the null pointer as `none`; this is an optimisation the checker never
sees.

## 7. Errors

| Message                                   | Section |
|-------------------------------------------|---------|
| `own payload in plain enum`              | 1       |
| `Welcome is not a type, write Packet.Welcome` | 2   |
| `int does not convert to Packet`          | 2       |
| `Packet.Data not handled`                 | 3       |
| `cannot consume p.bytes in a borrowing match, write if own p as` | 4 |
| `o.kind is a field; narrowing works on a local: ...` | 3 |
| `k is let mut and a pointer into it is kept (line 7)` | 3 |
