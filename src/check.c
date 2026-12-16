/* The checker: declarations, types, the single walk over each function body with
 * the ownership state, and the side tables the code generator reads.
 *
 * One translation unit on purpose: the walk is mutually recursive and its helpers are static, so
 * the C compiler inlines across all of it. The source is in parts, the files of check/, included
 * below in this order; each part has ---- headings inside it:
 *
 *   names.c      side tables, builtin names, module scope, prelude modules and name lookup
 *   generics.c   the type environment, instances, written types, build constants
 *   decls.c      collection, type declarations, signatures, what may cross to C
 *   hooks.c      open declarations, signature matching and per-type implementation lookup
 *   state.c      function state: ownership paths, scopes and locals, hints, use
 *   places.c     expressions, their parts: places, stack addresses and views, conversions,
 *                constant folding, narrowing, identifiers and fields, user-type indexing,
 *                argument marks
 *   lint.c       warnings for C shapes that have a pomar form: if chains, bare bools, plain calls
 *   calls.c      arguments, check_args, dot and bare lookup, prelude dispatch, inference of type arguments,
 *                finishing a call, calls on a type and through a *fn, JSON defaults,
 *                check_call, constructors
 *   builtins.c   operands, printing, power assert, #dump, check_builtin
 *   expr.c       expressions: joins, if, match and the variant tests, orelse, literals and
 *                casts, operators, check_expr
 *   stmt.c       blocks, let and set, jumps and loops, for and its lints, check_stmt
 *   program.c    check_fn, statics, builtin declarations, reachability, check_program */
#include "sema.h"
#include "load.h"
#include "os.h"

#include "check/names.c"
#include "check/generics.c"
#include "check/decls.c"
#include "check/hooks.c"
#include "check/state.c"
#include "check/places.c"
#include "check/lint.c"
#include "check/calls.c"
#include "check/builtins.c"
#include "check/expr.c"
#include "check/stmt.c"
#include "check/program.c"
