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

Narrowing follows the pointer: if `p: *Packet` then inside the branch `p:
*Packet.Welcome`, if `p: *mut Packet` then `*mut Packet.Welcome`.

```
fn rename(p: *mut Packet, nick: Str) {
    if mut p as Packet.Welcome { set p.nick = nick }
}
```

A writable narrowing is marked: `if mut p as …`. Without `mut`, the narrowed
pointer is read-only.

A place narrows too: a field path, and `x[i]` when `i` is a number or a binding
that cannot be set. The narrowing lasts until a write may change the place.
From there on the place is the whole enum again: reaching into the payload is
the error ``o.kind may have changed since `as Kind.Mesh` (written at line 12): match it again``.
These writes end it:

- `set` of the place's binding or of a part that holds it: `set o = …`,
  `set objs[h] = …` (another index counts, unless both are different numbers);
- `&mut` of the same, or a `mut` receiver: `reset(&mut o)`, `mut objs.push(x)`,
  `remove_at(&mut objs, h)`, `pool::remove(&mut ps, h)`, `mem::write`;
- a call of a `#block` parameter, which runs the caller's code;
- when the place may be reached through another pointer (it lies behind a
  pointer, in a global `let mut`, or in a local whose `&` or `&mut` was kept,
  `let p = &mut o`): a write through a pointer to a type that holds the enum,
  a call given a `*mut` that leads to one, and for a global any call.

Writes inside the payload (`set objs[h].kind.value = 4`), to other fields, and
to the place itself keep it: the place has the variant's type, so only that
variant can be stored. A write on one branch of an `if` ends the narrowing after
the `if`. In a loop, a write also reaches the reads before it, in the next round,
when the narrowing began outside the loop. `if x as …` on a narrowed place
matches it again.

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
        Data { free(own p.bytes) }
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
| `own payload in plain enum`              | 1       |
| `Welcome is not a type, write Packet.Welcome` | 2   |
| `int does not convert to Packet`          | 2       |
| `Packet.Data not handled`                 | 3       |
| `cannot consume p.bytes in a borrowing match, write if own p as` | 4 |
