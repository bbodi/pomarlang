# Enums

An enum is a tagged value: one of a fixed set of named variants, each with
its own payload. Variants are identified by their tag, never by their payload
type, so two variants may share a type and enums may nest freely.

## 1. Declaration

```
own enum Packet {
    Empty,                             // no payload
    Ping: int,                         // one payload, read as p.value
    Welcome { id: int, nick: ?Str },   // inline struct payload
    Stream { conn: own Conn },         // own payload
}
```

Every tag declares a type named `Packet.Tag`. `Packet.Welcome` is a struct
with fields `id` and `nick`, `Packet.Ping` wraps an `int` in a field named
`value`, `Packet.Empty` has no fields. These types can be used anywhere a
type can: parameters, fields, locals.

An enum is own if any payload is own, and must then be declared
`own enum`. The error otherwise is `own payload in plain enum`.

The intrinsic `Maybe[T]` is the enum `{ some: T, none }`. `?T` is sugar for
it: both spellings are the same type. Its
values `some(x)` and `none` need no prefix. `x == none` and `x != none` test
presence (also with `none` on the left), without comparing payloads.
`x == some(v)` is true when `x` holds a value equal to `v`, and false when it
is `none`; `x == y` of two `?T` is true when both are `none`, or both hold equal
values; `!=` is the opposite. The values compare by `T`'s own `==`: numbers,
`bool`, pointers, `Str` and enums without payloads by themselves, any other `T`
by a visible `op::eq(a: T, b: T) -> bool`; an enum with payloads and no `op::eq`
compares only against a variant without fields, by the tag. An own `T` does not
compare. A bare `x == v` is an error: when a field changes from `T` to `?T`, an
old `x == 0` would still compile and always be false.

A value of type `T` converts to `?T` by itself: `set x = n`, `return n`. A
literal does not: a number, string, char or bool literal, or arithmetic on
number literals, is written `some(3)`. A bare `set x = -1` into a `?int` is an
error, for the same reason: when a field changes from `T` to `?T`, an old `-1`
or `""` store would still compile and be a value, not `none`.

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
`let d = Dir.North` declares `d: Dir`, `some(Dir.North)` is a `?Dir`, and
`[Event.Key(1), Event.Quit]` is an `Array[Event]`. Payload-less enums compare with `==`.

In an enum with payloads, `==` and `!=` against a variant without payload
test the tag alone: `e == Event.Quit`. Two values of such an enum have no
`==` unless the enum writes `op::eq`, which wins when it exists. `int(v)` and
`#cast(int, v)` give the tag of a variant without payload, `int(Event.Quit)`,
in any enum. `#tag(x)` gives the tag of any enum value as an `int`, so an
`op::eq` compares tags first and payloads only for the variants that have one:

```
#impl(op::eq) fn equals(a: Event, b: Event) -> bool {
    if #tag(a) != #tag(b) then return false
    if a as Event.Key { if b as Event.Key then return a.value == b.value }
    return true
}
```

`#enum_count(T)` is the number of variants of the enum `T`, an `int` known at
compile time: `#enum_count(Packet)` is 4. Payloads do not change it, so the tags
of `T` are `0` to `#enum_count(T) - 1`, and a table with one slot per variant is
a `[#enum_count(T)]V` or a `[N]V` after `let N = #enum_count(T)`. In a generic
body it is the instance's, as `#sizeof(T)` is; a type that is not an enum is an
error. `#uint_for_bits(#enum_count(T))` is the smallest unsigned integer with a bit
per variant (grammar §4).

A plain `int` does not convert to `Packet`, `Packet.Ping(42)` is required.
The one exception is `?T`: `let n: ?int = 5` converts, there is nothing to
confuse.

## 3. Matching

`if x as Type.{ … }` matches every variant. The matched name is narrowed to
the variant type inside each branch.

```
fn describe(p: Packet) -> Str {
    if p as Packet.{
        Empty   => "empty"
        Ping    => fmt(mut allocator, "ping ", p.value)           // p: Packet.Ping
        Welcome => fmt(mut allocator, "hi ", p.id)                // p: Packet.Welcome
        Data    => fmt(mut allocator, len(p.bytes), " bytes")     // p: Packet.Data
    }
}
```

The match is exhaustive: a missing tag is the error `Packet.Data not
handled`. `else` covers every tag not listed and goes last, as in a value match; after arms that list every tag it never runs, which is an error. A branch is `=>` and one statement, or `=>` and a block:
`Data => { let n = len(p.bytes); log(n) }`. A statement ends at the end of its line or at a comma, so branches on
one line are `Empty => a, Ping => b`. An `else =>` belongs to the match, never to an `if` that ends the branch
before it. The match is an expression when every branch ends in a value.

One arm may name several variants: `Ping, Welcome => …` runs for either. No
single variant fits there, so `p` keeps the type `Packet`. A variant named
twice, in one arm or in two, is the error `Ping handled twice`.

Testing one tag:

```
if p as Packet.Welcome {
    log(p.id)
} else {
    log("not a welcome")
}
```

Outside an `if`'s own test, `x as V` is a `bool`: the tag is compared and
nothing narrows, so any value will do, a field, an element or `*p` included.
Like a bit operator, it mixes with no other operator without parentheses:
`assert(o.kind as Kind.Mesh)`, `not(p as Packet.Empty)`, `a and (p as
Packet.Ping)`. Only the test an `if` starts with, alone or as the leftmost
operand of its `and` chain, narrows: `if (p as Packet.Ping) and p.value > 1`
narrows `p` for the guard and the branch, `if a and (p as Packet.Ping)` tests
and `p` stays a `Packet`. Reading the tag moves nothing, so an own local is
tested without `own`.

Only a local name narrows: a `let`, a by-value parameter, or a binding of
`for`, `if let` or an arm, holding the enum itself. Nothing else can change it
behind the match's back. A field, an element, a global and anything reached
through a pointer, a pointer local or parameter included, do not narrow:
reaching into the payload is the error ``o.kind is a field; narrowing works on
a local: write if let k = o.kind as Kind.Mesh { ... } (set o.kind = k to write
it back)``.

**`if let k = x as V`** makes that local on the spot: `x`, any expression, is
read once into `k`, which is the `if`'s own, in scope in the branch, the guard
and the `else`, and gone after. `k` is what narrows, so a field, an element, a
call's result or `*p` is matched with no line before the `if`:

```
if let mesh = o.kind as Kind.Mesh {
    draw(mesh.value)
}
if let event = poll() as Event.{
    Key   => handle_key(event.code)
    Mouse => handle_mouse(event.x, event.y)
}
let size = if let k = xs[i].kind as Kind.Mesh then k.value else 0
if let k = (*p as Packet.Ping) and k.value > 1 { ... }    // a guard, as on if x as V
if let own job = queue.take() as Job.{ ... }             // an own value: the binding is own, every arm consumes it
```

`k` is a read-only copy: nothing can change it behind the match's back, which is
why it may narrow where `o.kind` may not. To change the variant's fields, copy
into a `let mut` and write it back:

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
    Plain => { net::write(&mut s.value, mut allocator, data); put_back(mut c, own s) }
    ...
}
```

On plain values, `if x == { … }` picks the first case whose value equals `x`:

```
fn kind(ch: u8) -> Str {
    if ch == {
        c'+', c'-'                     => "op"
        c'0'..=c'9'                    => "digit"
        c'a'..=c'z', c'A'..=c'Z', c'_' => "name"
        else                           => "other"
    }
}
```

A case is a literal, an `ALL_CAPS` constant, a payload-free variant or a range of them (`a..b` leaves `b`
out, `a..=b` takes it); a variable is an error, since an `if` says that better. The cases compare with `==` (a
range with `>=` and `<` or `<=`), top to bottom; the same literal twice is an error, and `else` goes last. It
is left out exactly when the cases cover every value, `true` and `false`, or every variant of an enum without payloads:
there it would never run, which is an error (`true and false are both handled: the else never runs`);
for any other type it is required, and a missing variant is named: `Green, Blue missing`. `x` is read once: a call is evaluated before the first case. In
a value position (`let k = if x == { … }`) `x` must be a name or a field path.

## 4. Consuming an own enum

`own` on the matched value means the match consumes it. Every branch then
owns its payload and must consume it. Variants with nothing own inside have
nothing to do.

```
fn drop_packet(p: own Packet) {
    if own p as Packet.{
        Stream => close(own p.conn)
        else   => {}
    }
}
```

Without `own`, a match on an own value borrows: the branches may read the
payload and consume nothing, and `p` stays live after the `if`. Attempting to
move `p` or an own field like `p.conn` out inside a borrowing match is an error
(`cannot consume p.conn in a borrowing match, write if own p as`). A
single-variant consuming match `if own p as Packet.Stream { ... } else { ... }`
requires an `else` branch that consumes the remaining variants. The ownership
chapter has the path rules.

## 5. Nesting

An enum inside an enum is a payload like any other. Each level has its own
tags, so nothing collides.

```
enum Event { Net: Packet, Key: int, Quit }

if ev as Event.{
    Net  => { let p = ev.value; if p as Packet.{ Ping => pong(p.value), else => {} } }
    Key  => handle_key(ev.value)
    Quit => return
}
```

`??int` works the same way: `none` is the outer tag when the expected type
is `??int`, `some(none)` the inner one.

## 6. Layout

A tag followed by the largest payload. Tags are numbered in declaration
order and sized to fit: one byte for an enum of up to 256 variants, four
past that. The payload starts at its own alignment, so an enum without
payloads is one byte, an `Array` of them one byte each, and
`enum Cell { Empty, Wall: u8 }` is two. The layout is the compiler's to
choose: a file or wire format writes `int(x)` and reads `Color(n)`, never
the enum's bytes. `?T` and `T | E` are laid out the same way, a one-byte
tag and the payload: `?Color` and `?u8` are two bytes, `?int` sixteen, and
zeroed memory is `none`. No pointers, no heap.

`?*T`, `?*mut T` and `?*fn` have no tag: the value is the pointer and
`none` is the null pointer, so each is eight bytes, a C pointer exactly.
A `*T` is never null; a pointer that may be absent is a `?*T`, and `&x`
passes where one is taken.

## 7. Errors

| Message                                   | Section |
|-------------------------------------------|---------|
| `own payload in plain enum`              | 1       |
| `Welcome is not a type, write Packet.Welcome` | 2   |
| `int does not convert to Packet`          | 2       |
| `Packet has payloads, so no ==: ...`      | 2       |
| `int(x) takes a variant without payload, not Packet; #tag(x) gives the variant number` | 2 |
| `#tag takes an enum value, not int`       | 2       |
| `#enum_count takes an enum type, not int` | 2       |
| `Packet.Data not handled`                 | 3       |
| `the else arm goes last`                  | 3       |
| `every variant of Packet is handled: the else never runs` | 3 |
| `cannot consume p.conn in a borrowing match, write if own p as` | 4 |
| `if own x as V needs an else that consumes the other variants` | 4 |
| `o.kind is a field; narrowing works on a local: ...` | 3 |
| `k is let mut and a pointer into it is kept (line 7)` | 3 |
