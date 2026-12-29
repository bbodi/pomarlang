# Grammar

The grammar is context free and reads left to right with one token of
lookahead. What a name is, a type, a value, a module, a variant, is
visible in its spelling and position; the parser never consults a symbol
table.

## 1. Lexical

**Casing.** `CamelCase` (a capital letter and at least one lowercase letter)
is a type, an enum variant, or an error name. `snake_case` is a value,
function, field, module, or label. A name with no lowercase letter and at
least two capital letters, such as `MAX_LAMPS` or `KEY_F1`, is a value too,
for constants. Digits and underscores do not count as letters, so a name
with one capital letter (`T`, `F1`, `F12`, `V2`, `A4`) is a type name, usable
for type parameters, variants and short struct names. The numeric
type names are keywords. A `CamelCase` name followed by `(` is a
constructor, by `.CamelCase` a nested type, by `.{` a match table.

**Keywords.**
```
fn let mut set own if then else as loop while for in break continue return
struct enum import pub extern and or not orelse
true false none
int uint usize isize i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool
```
`none` is the optional literal. `error` introduces a top-level declaration
when followed by a type name. Elsewhere it is an ordinary identifier.
`use` starts a declaration when followed by a module name.
`some`, `clone`, `forget`, `panic` and `fmt` are builtins.

**Literals.** Integer `123`, `0xff`, `0o755`, `0b1010`. Float
`1.0`, `1e9`, always with a digit on both sides of the dot. A `_` between two
digits groups them, in any part of any number: `1_000_000`, `0xFF_FF`, `1e1_0`.
A `_` next to anything but a digit is an error (`1_`, `1__0`, `0x_FF`, `1_.5`, `1_e3`). String
`"…"` with escapes `\n \t \r \0 \\ \" \' \$ \xNN \uXXXX \UXXXXXXXX`; `${expr}` inside one makes a text template, lexed as a head piece, the expression's tokens and a middle or tail piece
(strings chapter, 2). Byte `c'a'`, one token. Range
`a..b` is an operator, so `1..2` lexes as `1`, `..`, `2`.

**Comments.** `//` to end of line. No block comments.

**Directives.** `#` followed by a name is one token: `#cast #bitcast #sizeof #typeid #enum_count #uint_for_bits #tag
#caller_location #dump #debugger #block #text #alloc #unsafe #packed #link #embed #library #framework #c_source #js_source`, and in
`std/` only `#builtin` and `#any`.

**Newlines.** A newline ends a statement unless the previous token is one
of: a binary operator, `,`, `(`, `[`, `{`, `=>`, `=`, `.`, `::`, or the
keywords `then`, `else`, `in`, `as`, `orelse`, or the next line starts with `.name`
(a chain written one call a line; `..` does not count) or with `then` (a long `if`
condition, its arm on the next line). The lexer emits a `NL`
token in every other case, and the parser treats `NL` as the statement
terminator. `;` is accepted as an explicit separator, for short one-line
blocks.

## 2. Module

```
module      = { NL } { import NL } { ( decl | use ) NL }
import      = "import" string [ "as" snake ]
use         = "use" snake { "," snake }
decl        = [ "pub" ] ( fn_decl | struct_decl | union_decl | error_decl
            | global_decl | extern_decl )
            | "#library" "(" string { "," arg } ")"
            | "#framework" "(" string { "," arg } ")"
            | "#c_source" "(" string { "," arg } ")"
            | "#js_source" "(" string ")"
```

## 3. Declarations

```
fn_decl     = { "#unsafe" | "#alloc" } "fn" fn_name [ tparams ] "(" [ params ] ")" [ "->" type ] abody
            | "#decl" "fn" snake tparams "(" [ params ] ")" [ "->" type ]
            | "#impl" "(" snake "::" snake ")" "fn" fn_name [ tparams ] "(" [ params ] ")" [ "->" type ] abody
            | "#builtin" "fn" fn_name [ tparams ] "(" [ params ] ")" [ "->" type ]   (* std prelude only, no body *)
fn_name     = [ Camel "." ] snake | Camel   (* Camel ".": type function; Camel: type constructor *)
tparams     = "[" tparam { "," tparam } [ "," ] "]"
tparam      = [ "plain" | "own" ] Camel | snake   (* lowercase: mutability param m *)
params      = param { "," param } [ "," ]
param       = [ "own" | "mut" ] snake ":" type [ "=" expr ]   (* mut: a writable copy; not in a #block type *)
struct_decl = [ "#packed" ] [ "#builtin" ] [ "own" ] "struct" Camel [ tparams ] [ "{" NL { [ "pub" ] field NL } "}" ]
field       = snake ":" type          (* "pub" only on a struct declaration's fields *)
union_decl  = [ "own" ] "enum" Camel [ tparams ] "{" NL { variant [ "," ] NL } "}"
variant     = Camel [ ":" type | "{" NL { field NL } "}" ]
error_decl  = [ "own" ] "error" Camel [ "{" NL { field NL } "}" | "=" Camel { "|" Camel } ]
global_decl = "let" ( snake | "_" ) [ ":" type ] "=" expr
            | "#unsafe" "let" "mut" snake [ ":" type ] "=" expr
extern_decl = [ "#link" "(" string ")" ] [ "#alloc" ] "extern" "fn" snake "(" [ params ] ")" [ "->" type ]
```

## 4. Types

```
type        = type_one { "|" type_one }           // T | E1 | E2, or an inline error set
type_one    = [ "own" ] ( ptr_type | slice_type | fixed_type | named_type | numeric | uint_bits | "struct" "{" NL { field NL } "}" | "(" type ")" )
ptr_type    = "*" [ "mut" | snake ] type_one | "?" type_one | fn_type
fn_type     = "*" { "#alloc" | "#unsafe" } "fn" "(" [ fn_param { "," fn_param } ] ")" [ "->" type ]   // a function's address; each mark at most once
fn_param    = [ "own" | "mut" ] [ snake ":" ] type  // the name is documentation
slice_type  = "[" "]" [ "mut" ] type_one            // []int is Slice[int], []mut u8 is Slice[u8, mut]
fixed_type  = "[" count "]" type_one                // [64]int, [8][8]Cell, *[32]u8
count       = integer | ALL_CAPS | snake "::" ALL_CAPS | "#enum_count" "(" type ")"   // the constant may be a global let made of literals, #enum_count and arithmetic
named_type  = [ snake "::" ] Camel { "." Camel } [ "[" type_args "]" ]
            | "#block" "(" [ params | "..." ] ")" [ "->" type ] | "#text"   (* ... only in #decl *)
type_args   = type { "," type }
numeric     = "int" | "uint" | … | "f64"
uint_bits   = "#uint_for_bits" "(" expr ")"         // the smallest unsigned integer type with that many bits
```

In type position `[` followed by a count and `]` starts a fixed array, and an empty `[]` a slice: `[]T` is another
spelling of `Slice[T]`, `[]mut T` of `Slice[T, mut]`. The element type follows the brackets in both. A count is a number, an
ALL_CAPS constant, `mod::CONST` or `#enum_count(E)`. `*[N]T` is a pointer to a fixed array, `*[]T` a pointer to a slice. `?T` binds tighter than `*`: `*?T` is a pointer to an optional. Module
qualification on a type is `snake "::" named_type`.

`#uint_for_bits(N)` is the smallest unsigned integer type that holds `N` bits: `u8` for 1 to 8, `u16` for 9 to 16,
`u32` for 17 to 32, `u64` for 33 to 64. `N` is a compile-time integer by the rules of a fixed array's count, and
arithmetic on those: `#uint_for_bits(WORD * 2)`, `#uint_for_bits(#enum_count(E))`. Any other `N`, or one outside
1 to 64, is an error. In a generic it follows the instance, so `struct Mask[plain E] { bits: #uint_for_bits(#enum_count(E)) }`
is one byte for an enum of up to 8 variants and fails to compile for one of more than 64.

## 5. Statements

```
block       = "{" NL { stmt NL } "}"
stmt        = let_stmt | set_stmt | if_stmt | loop_stmt | while_stmt
            | for_stmt | "break" [ snake ] | "continue" [ snake ]
            | "return" [ expr ] | label stmt | use | expr
let_stmt    = "let" [ "mut" | "own" ] snake [ ":" type ] "=" [ "own" ] expr
            | "let" "_" [ ":" type ] "=" expr        // explicit discard
set_stmt    = [ "#unsafe" ] "set" place ( "=" | "+=" | "-=" | "*=" | "/=" ) [ "own" ] expr
if_stmt     = "if" cond body [ "else" ( if_stmt | tail ) ]
            | "if" "let" [ "mut" | "own" ] snake "=" [ "own" ] expr body [ "else" [ snake ] tail ]
            | "if" "let" [ "own" ] snake "=" [ "own" ] expr "as" named_type ".{" NL { arm NL } "}"
            | "if" "let" [ "own" ] snake "=" [ "own" ] expr "as" named_type body [ "else" ( if_stmt | tail ) ]
            | "if" [ "own" ] expr "as" named_type ".{" NL { arm NL } "}"
            | "if" [ "own" ] expr "as" named_type body [ "else" ( if_stmt | tail ) ]
            | "if" expr "==" "{" NL { case NL } [ "else" does NL ] "}"   // no else: true and false, or every variant, listed
body        = abody | "then" stmt                // the then form takes one statement; as a statement each arm leaves
tail        = abody | stmt                       // a bare statement only after then
arm         = ( Camel { "," Camel } | "else" ) does
case        = pattern { "," pattern } does      // pattern: a literal, a constant, a payload-free variant, or a .. / ..= range of them
does        = "=>" ( block | stmt )              // a statement ends at NL or ","; else => is never the else of an if before it
cond        = expr
loop_stmt   = "loop" abody
while_stmt  = "while" expr abody
for_stmt    = "for" for_var { "," for_var } "in" expr abody
for_var     = [ "mut" ] snake
abody       = block
label       = snake ":"
place       = snake { "." snake | "[" expr "]" } | "*" place
```

A `for` that writes into what it loops over has `mut` on its last variable and
`&mut` on the container: `for mut p in &mut a`, and `for mut p in mut a` when `a`
is already a `*mut` pointer (a parameter). With `mut` on the variable and no
mark on the container, `for mut row in rows`, the loop reads the container and
writes through the `*mut` in each element's copy (mutation chapter, 2).
`for p in &mut a` and `for mut p in &a` are errors.

`if … then expr else expr` is an expression, section 6. A statement that
starts with `if` is the statement form. Written with `then`, with or without
`else`, it is only a guard: each arm must leave (`return`, `break`, `continue`,
or a call that never returns, like `panic` or a `-> Never` function). Any other
arm goes in a block, or the `if` becomes a value.

An expression statement must give no value: its type is `Nothing` or `Never`, or
it is a `#dump`. Any other value left unused is an error, that of a call
(`xs.pop()`, `f(x)`, `maybe() orelse 0`) as well as that of an operator (`- b`,
`a == b`) or a bare name. Bind it, or write `let _ = expr` to discard it. `let _`
takes no own value: that one must be consumed. So a long binary expression cannot
be split by accident: break it after the operator, not before it.

```
let left = if ready {
    total(10)      // error: unused value of type int; if continuing onto the next line, put - at the end of this line
        - used
} else { 0 }
```

## 6. Expressions

The tiers every language agrees on have precedence; left to right within a tier. The bit
operators and `orelse` have none: a chain of them holds one operator, and mixing it with
any other needs parentheses. An operand of `and` or `or` is a value or a comparison of two values; a
comparison with arithmetic or a range in it is wrapped as one unit, so each side of the `and` reads as one
chunk: `a == b and (i + 1 < n)`, not `a == b and i + 1 < n` or `a == b and (i + 1) < n`.
Two comparisons in a row (`a < b < c`) are an error, and so is
`not` followed by a comparison or arithmetic operator (`not a == b`): write `not (a == b)` or `(not a) == b`;
`not a and b` is fine, it reads the same everywhere.

```
expr        = or_expr | cmp_expr | unary { bitop unary } | unary { "orelse" orelse_rhs }
orelse_rhs  = "return" | "break" [ snake ] | "continue" [ snake ] | snake block | block | expr
or_expr     = and_expr { "or" and_expr }
and_expr    = bool_opnd { "and" bool_opnd }
bool_opnd   = unary [ cmp_op unary | "as" named_type ]          // wider comparisons go in parentheses
cmp_expr    = range_expr [ cmp_op range_expr | "as" named_type ]
range_expr  = add_expr [ ( ".." | "..=" ) add_expr ]
add_expr    = mul_expr { ( "+" | "-" ) mul_expr }
mul_expr    = unary { ( "*" | "/" | "%" ) unary }
cmp_op      = "==" | "!=" | "<" | "<=" | ">" | ">="
bitop       = "&" | "|" | "^" | "<<" | ">>"
unary       = [ "-" | "not" | "~" | "*" | "&" [ "mut" ] | "mut" | "own" ] postfix
postfix     = primary { "." snake [ "[" type_args "]" ] [ call_args ] | "." Camel | "[" expr "]" | "[" type_args "]" call_args | call_args }
call_args   = "(" [ arg { "," arg } [ "," ] ] ")"
arg         = [ snake "=" ] [ "own" | "mut" | "&" "mut" ] expr
primary     = literal | snake [ "::" snake ] | Camel { "." Camel } [ "[" type_args "]" ] [ call_args ]
            | "(" expr ")" | "struct" call_args | block_expr | if_expr
            | conversion | directive | "[" [ expr { "," expr } ] "]" | fixed_lit
fixed_lit   = fixed_type "(" "fill" "=" expr ")" | fixed_type "[" [ expr { "," expr } ] "]"
block_expr  = "{" [ [ "mut" ] snake { "," [ "mut" ] snake } "=>" ] { stmt NL } "}"   // => only after parameters
if_expr     = "if" expr "then" expr "else" expr
            | "if" "let" [ "mut" | "own" ] snake "=" [ "own" ] expr "then" expr "else" [ snake ] ( expr | block )
            | "if" "let" [ "own" ] snake "=" [ "own" ] expr "as" named_type "then" expr "else" expr
            | "if" [ "own" ] expr "as" named_type "then" expr "else" expr
conversion  = numeric "(" expr ")"            // u8(x): checked
directive   = "#cast" "(" type "," expr ")" | "#bitcast" "(" type "," expr ")"
            | "#sizeof" "(" type ")" | "#typeid" "(" type ")" | "#enum_count" "(" type ")" | "#tag" "(" expr ")"
            | "#caller_location" | "#dump" expr | "#debugger" | "#unsafe" postfix | "#alloc" postfix | "#embed" "(" string ")"
binop       = "+" | "-" | "*" | "/" | "%" | "==" | "!=" | "<" | "<=" | ">" | ">="
            | "and" | "or" | "&" | "|" | "^" | "<<" | ">>" | ".." | "..=" | "orelse"
```

`#alloc` marks a call that may obtain OS memory. Its caller must also be declared `#alloc`;
global initializers permit such calls. A text template is valid only at a text consumer,
such as `println`, `fmt` or a `#text` parameter.

- `expr orelse expr` and `expr orelse snake block` are the two `orelse`
  forms. `orelse` is a binary operator for the chain rule, so
  `a + b orelse 0` needs parentheses.
- `Camel { "." Camel } call_args` is a constructor or a variant with a
  payload: `Point(x = 1)`, `Packet.Ping(42)`. Without `call_args` it is a
  payload-less variant: `Packet.Empty`. `Camel[types] "." snake call_args` is a
  constructor call: `Box[Ship].of(8)`, `Str.from_bytes(b)`,
  `#unsafe Array[u8].from_ptr(p, n)`, `Array[int].with_cap(mut allocator, 8)`, `String.with_cap(mut allocator, 64)`. `Name(`
  followed by a name and `=` is a struct literal; `Array(int)`, type arguments
  in parentheses, is an error that names the bracket form.
- `snake "::" snake` is a module-qualified function or global. A function's
  name, bare or qualified, used where a value goes is its address, of type
  `*fn(...)` (functions.md, 9). `snake "::" Camel` is a module-qualified type
  and lives in `type`.
- A `block_expr` handed to a `#block` parameter is a block. Anywhere else
  it is a block expression: it has no parameters, runs on the spot, and its
  last expression is its value, `let bg = { let mut c = base; if hot { set c = lit }; c }`
  (blocks.md, 7). A call's block goes to its `#block` parameter when it has one.
- `&` at operand start is address-of; after an operand it is bitwise and.
  Same for `*`.

## 7. Why it is context free

| Question               | Answered by                                    |
|------------------------|------------------------------------------------|
| type or value?         | casing, or position after `:` and `->`         |
| module or value?       | the `::` that follows                          |
| constructor or call?   | casing of the name before `(`                  |
| variant or type?       | same thing: a variant is a nested type          |
| block or literal?      | `{` is always a block; literals use `(`         |
| deref or multiply?     | operand start or after an operand               |
| label or let?          | `snake ":"` at statement start                  |
| statement end?         | the `NL` token, by the lexer's previous-token rule |

## 8. Errors the parser reports

| Message                                          |
|--------------------------------------------------|
| `mixed operators need parentheses`               |
| `comparison chains are not allowed, use parentheses` |
| `not needs parentheses: write not (a == b) or (not a) == b` |
| `there is no ?: write orelse return`             |
| `there is no as: write f64(x)`                   |
| `there is no &&: write and` (also `||`, `!`)     |
| `else needs a block: write else { ... }`         |
| `if needs then or a block: write if c then return` |
| `then with no else is for leaving: return, break, continue or panic; anything else goes in a block, if ... { ... }` |
| `an if statement with then and else is for leaving too: for a value write set x = if c then a else b; anything else goes in blocks, if ... { ... } else { ... }` |
| `there is no match: write if x == { ... } for values` |
| `there is no while let: write loop { ... }`      |
| `there are no impl blocks`                       |
| `there are no tuples: write a struct`            |
| `expected a type, found snake_case name`         |
| `a fixed array takes (fill = x) or [elements]`   |
| `write c'a' for a byte or "a" for a Str`         |
| `struct literal uses parentheses: Point(x = 1)`  |
| `expected an expression, found newline`         |

In an expression, `[` opens a list literal, except that `[N]` (one integer
literal or ALL_CAPS name) directly followed by a type token (a numeric
keyword, `bool`, a `Camel` name, `[`, `*`, `?`) is a fixed-array type, and
`(fill = x)` or `[elements]` must follow it. The decision looks at three
tokens and nothing else. In `[N]Camel(fill = x)` the parenthesis is the fill,
never type arguments. In `[N]Camel[a, b]` the `[` after the element type holds type arguments only when the
literal's own `(` or `[` follows its `]`: `[3]Pair[int, Str](fill = x)` is an array of `Pair[int, Str]`, `[3]int[1, 2, 3]`
is three ints.
