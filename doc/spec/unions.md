# Unions

A union is a tagged value: one of a fixed set of named variants, each with
its own payload. Variants are identified by their tag, never by their payload
type, so two variants may share a type and unions may nest freely.

## 1. Declaration

```
union Packet {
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

A union is own if any payload is own, and must then be declared
`own union`. The error otherwise is `own payload in plain union`.

The intrinsic `Maybe(T)` is the union `{ some: T, none }`. `?T` is sugar for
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

A value of a variant type converts to its union with nothing written,
because the tag is part of the type:

```
fn make_welcome(id: int) -> Packet.Welcome { return Packet.Welcome(id = id, nick = none) }
let p: Packet = make_welcome(1)
```

Where no type is expected, a variant value has the type of its union:
`let d = Dir.North` declares `d: Dir`, and `[Event.Key(1), Event.Quit]` is an
`Array(Event)`. Payload-less unions compare with `==`.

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

Narrowing follows the pointer: if `p: *Packet` then inside the branch `p:
*Packet.Welcome`, if `p: *mut Packet` then `*mut Packet.Welcome`.

```
fn rename(p: *mut Packet, nick: Str) {
    if mut p as Packet.Welcome { set p.nick = nick }
}
```

A writable narrowing is marked: `if mut p as …`. Without `mut`, the narrowed
pointer is read-only.

## 4. Consuming an own union

`own` on the matched value means the match consumes it. Every branch then
owns its payload and must consume it. Variants with nothing own inside have
nothing to do.

```
fn drop_packet(own p: Packet) {
    if own p as Packet.{
        Data { free(own p.bytes) }
        else {}
    }
}
```

Without `own`, a match on an own value borrows: the branches may read the
payload and consume nothing. The ownership chapter has the path rules.

## 5. Nesting

A union inside a union is a payload like any other. Each level has its own
tags, so nothing collides.

```
union Event { Net: Packet, Key: int, Quit }

if ev as Event.{
    Net  { if ev.value as Packet.{ Ping { pong(ev.value.value) }, else {} } }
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
| `own payload in plain union`              | 1       |
| `Welcome is not a type, write Packet.Welcome` | 2   |
| `int does not convert to Packet`          | 2       |
| `Packet.Data not handled`                 | 3       |
| `cannot consume p.bytes in a borrowing match, write if own p as` | 4 |
