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
struct enum error import pub extern arena and or not orelse
true false
int uint usize isize i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool
```
`none`, `some`, `ok`, `err`, `clone`, `forget`, `panic`, `fmt` are
builtin functions, not keywords. `use` is not a keyword either: it starts a
`use` only when a module name follows it.

**Literals.** Integer `123`, `0xff`, `0o755`, `0b1010`, with `_` separators. Float
`1.0`, `1e9`, always with a digit on both sides of the dot. String
`"…"` with escapes `\n \t \r \0 \\ \" \' \$ \xNN \uXXXX \UXXXXXXXX`; `${expr}` inside one makes it
`fmt(...)` of its pieces, lexed as a head piece, the expression's tokens and a middle or tail piece
(strings chapter, 2). Byte `c'a'`, one token. Range
`a..b` is an operator, so `1..2` lexes as `1`, `..`, `2`.

**Comments.** `//` to end of line. No block comments.

**Directives.** `#` followed by a name is one token: `#cast #bitcast #sizeof
#here #block #unsafe #packed #link #embed #library #framework #c_source`, and in
`std/` only `#builtin` and `#any`.

**Newlines.** A newline ends a statement unless the previous token is one
of: a binary operator, `,`, `(`, `[`, `{`, `=>`, `=`, `.`, `::`, or the
keywords `then`, `else`, `in`, `as`, `orelse`, or the next line starts with `.name`
(a chain written one call a line; `..` does not count). The lexer emits a `NL`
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
```

## 3. Declarations

```
fn_decl     = [ "#unsafe" ] "fn" snake [ tparams ] "(" [ params ] ")" [ "->" type ] block
            | "#builtin" "fn" snake [ tparams ] "(" [ params ] ")" [ "->" type ]   (* std prelude only, no body *)
params      = param { "," param } [ "," ]
param       = [ "own" | "mut" ] snake ":" type [ "=" expr ]   (* mut: a writable copy; not in a #block type *)
struct_decl = [ "own" ] "struct" Camel "{" NL { [ "pub" ] field NL } "}"
field       = snake ":" type          (* "pub" only on a struct declaration's fields *)
union_decl  = [ "own" ] "enum" Camel "{" NL { variant NL } "}"
variant     = Camel [ ":" type | "{" NL { field NL } "}" ]
error_decl  = [ "own" ] "error" Camel [ "{" NL { field NL } "}" | "=" Camel { "|" Camel } ]
global_decl = "let" snake [ ":" type ] "=" expr
            | "#unsafe" "let" "mut" snake [ ":" type ] "=" expr
extern_decl = [ "#link" "(" string ")" ] "extern" "fn" snake "(" [ params ] ")" [ "->" type ]
```

A `#packed` directive may precede `struct`.

## 4. Types

```
type        = type_one [ "or" type_one ]          // T or E is Result(T, E)
type_one    = ptr_type | fixed_type | named_type | numeric | "struct" "{" NL { field NL } "}"
ptr_type    = "*" [ "mut" ] ( slice_type | type_one ) | "?" type_one | fn_type
fn_type     = "*" "fn" "(" [ fn_param { "," fn_param } ] ")" [ "->" type ]   // the address of a plain function
fn_param    = [ "own" | "mut" ] [ snake ":" ] type  // the name is documentation
slice_type  = "[" type "]"                          // *[int] is *Slice(int), *mut [u8] is *mut Slice(u8)
fixed_type  = "[" count "]" type_one                // [64]int, [8][8]Cell, *[32]u8
count       = integer | ALL_CAPS | snake "::" ALL_CAPS   // the constant may be a global let made of literals and arithmetic
named_type  = [ "?" ] Camel { "." Camel } [ "(" type_args ")" ]
            | "#block" "(" [ params ] ")" [ "->" type ]
type_args   = type { "," type }
numeric     = "int" | "uint" | … | "f64"
```

In type position `[` followed by a count and `]` starts a fixed array. After `*` or `*mut`, a `[` that is
not a count starts the sugar for a slice: `*[T]` is `*Slice(T)`. The brackets decide: a number, an ALL_CAPS
constant or `mod::CONST` inside means `*[N]T`, a pointer to a fixed array; a type inside means a slice. `?T` binds tighter than `*`: `*?T` is a pointer to an optional. Module
qualification on a type is `snake "::" named_type`.

## 5. Statements

```
block       = "{" NL { stmt NL } "}"
stmt        = let_stmt | set_stmt | if_stmt | loop_stmt | while_stmt
            | for_stmt | arena_stmt | "break" [ snake ] | "continue" [ snake ]
            | "return" [ expr ] | label stmt | use | expr
let_stmt    = "let" [ "mut" ] snake [ ":" type ] "=" expr
            | "let" [ "mut" ] snake "=" "own" expr
set_stmt    = [ "#unsafe" ] "set" place ( "=" | "+=" | "-=" | "*=" | "/=" ) [ "own" ] expr
if_stmt     = "if" cond body [ "else" ( if_stmt | tail ) ]
            | "if" "let" snake "=" [ "own" ] expr body [ "else" [ snake ] tail ]
            | "if" [ "own" ] expr "as" named_type ".{" NL { arm NL } "}"
            | "if" [ "own" ] expr "as" named_type body [ "else" ( if_stmt | tail ) ]
            | "if" expr "==" "{" NL { case NL } [ "else" block NL ] "}"   // no else: true and false, or every variant, listed
body        = block | "then" stmt                // the then form takes one statement
tail        = block | stmt                       // a bare statement only after then
arm         = ( Camel | "else" ) block
case        = pattern { "," pattern } block     // pattern: a literal, a constant, a payload-free variant, or a .. / ..= range of them
cond        = expr
loop_stmt   = "loop" block
while_stmt  = "while" expr block
for_stmt    = "for" for_var { "," for_var } "in" expr block
for_var     = [ "mut" ] snake
arena_stmt  = "arena" block
label       = snake ":"
place       = snake { "." snake | "[" expr "]" } | "*" place
```

A `for` that writes into what it loops over has `mut` on its last variable and
`&mut` on the container: `for mut p in &mut a`, and `for mut p in mut a` when `a`
is already a `*mut` pointer (a parameter). Any other spelling is an error.

`if … then expr else expr` is an expression, section 6. A statement that
starts with `if` is the statement form.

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
expr        = or_expr | unary { bitop unary } | unary { "orelse" orelse_rhs }
or_expr     = and_expr { "or" and_expr }
and_expr    = bool_opnd { "and" bool_opnd }
bool_opnd   = unary [ cmp_op unary ]          // wider comparisons go in parentheses
cmp_expr    = range_expr [ cmp_op range_expr ]
range_expr  = add_expr [ ( ".." | "..=" ) add_expr ]
add_expr    = mul_expr { ( "+" | "-" ) mul_expr }
mul_expr    = unary { ( "*" | "/" | "%" ) unary }
cmp_op      = "==" | "!=" | "<" | "<=" | ">" | ">="
bitop       = "&" | "|" | "^" | "<<" | ">>"
unary       = [ "-" | "not" | "~" | "*" | "&" [ "mut" ] | "mut" | "own" ] postfix
            | "in" "(" expr ")" expr
postfix     = primary { "." snake [ call_args ] | "." Camel | "[" expr "]" | call_args }
call_args   = "(" [ arg { "," arg } [ "," ] ] ")"
arg         = [ snake "=" ] [ "own" | "mut" | "&" "mut" ] expr
primary     = literal | snake [ "::" snake ] | Camel { "." Camel } [ call_args ]
            | "(" expr ")" | "struct" call_args | block_expr | if_expr
            | conversion | directive | "[" [ expr { "," expr } ] "]" | fixed_lit
fixed_lit   = fixed_type "(" "fill" "=" expr ")" | fixed_type "[" [ expr { "," expr } ] "]"
block_expr  = "{" [ snake { "," snake } "=>" ] { stmt NL } "}"   // => only after parameters
if_expr     = "if" expr "then" expr "else" expr
            | "if" "let" snake "=" [ "own" ] expr "then" expr "else" [ snake ] ( expr | block )
            | "if" [ "own" ] expr "as" named_type "then" expr "else" expr
conversion  = numeric "(" expr ")"            // u8(x): checked
directive   = "#cast" "(" type "," expr ")" | "#bitcast" "(" type "," expr ")"
            | "#here" | "#unsafe" postfix | "#embed" "(" string ")"
binop       = "+" | "-" | "*" | "/" | "%" | "==" | "!=" | "<" | "<=" | ">" | ">="
            | "and" | "or" | "&" | "|" | "^" | "<<" | ">>" | ".." | "..=" | "orelse"
```

`in(dest)` covers the whole following expression, including both sides of
`orelse`. Parenthesise `(in(dest) a)` to end the redirect before a following operator.

- `expr orelse expr` and `expr orelse snake block` are the two `orelse`
  forms. `orelse` is a binary operator for the chain rule, so
  `a + b orelse 0` needs parentheses.
- `Camel { "." Camel } call_args` is a constructor or a variant with a
  payload: `Point(x = 1)`, `Packet.Ping(42)`. Without `call_args` it is a
  payload-less variant: `Packet.Empty`. `Camel(types) "." snake call_args` is a
  constructor call: `Pool(Ship).make(8)`, `Str.from_bytes(b)`,
  `#unsafe Array(u8).from_ptr(p, n)`, `Array(int).with_cap(8)`, `String.with_cap(64)`. `Name(`
  followed by a name and `=` is a struct literal; `Array(T, cap = n)`, the old constructor,
  starts with a type and is an error that names the function to write.
- `snake "::" snake` is a module-qualified function or global. A function's
  name, bare or qualified, used where a value goes is its address, of type
  `*fn(...)` (functions.md, 9). `snake "::" Camel` is a module-qualified type
  and lives in `type`.
- A `block_expr` is only valid as an argument to a `#block` parameter;
  the checker enforces that, the parser only parses it.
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
| `there is no ?: write orelse e { return e }`     |
| `there is no as: write f64(x)`                   |
| `there is no &&: write and` (also `||`, `!`)     |
| `else needs a block: write else { ... }`         |
| `if needs then or a block: write if c then ...`  |
| `there is no match: write if x == { ... } for values` |
| `there is no while let: write loop { ... }`      |
| `there are no impl blocks`                       |
| `there are no tuples: write a struct`            |
| `expected a type, found snake_case name`         |
| `a fixed array takes (fill = x) or [elements]`   |
| `write c'a' for a byte or "a" for a Str`         |
| `struct literal uses parentheses: Point(x = 1)`  |
| `unexpected newline, line ends in an operand`    |

In an expression, `[` opens a list literal, except that `[N]` (one integer
literal or ALL_CAPS name) directly followed by a type token (a numeric
keyword, `bool`, a `Camel` name, `[`, `*`, `?`) is a fixed-array type, and
`(fill = x)` or `[elements]` must follow it. The decision looks at three
tokens and nothing else. In `[N]Camel(fill = x)` the parenthesis is the fill,
never type arguments.
