/* The code generator: one walk per function over the checked AST, emitting tinygen calls.
 * Scalars are tinygen values; everything else lives in memory and is passed around as an
 * address. Inline functions (with #block parameters) are expanded at every call.
 *
 * One translation unit, like check.c. The source is in parts, the files of gen/, included below
 * in this order; each part has ---- headings inside it:
 *
 *   state.c      storage of declarations, frames and loops, types, runtime calls, the call
 *                chain a panic prints, conversions, places
 *     ranges.c   included by state.c before gen_place: scoped integer and bounds proofs
 *   expr.c       operators, constructors and literals, gen_expr, clone tables, calls, inline
 *                functions, branches
 *   stmt.c       return and jumps, loops, set, gen_stmt
 *   builtins.c   printing, assert and #dump, math and sort, gen_builtin
 *   effects.c    function effects and pointer parameter inference for program.c
 *   program.c    gen_fn, thread entries, default printers, statics and the entry, the worker
 *                threads and gen_program */
#include "load.h"
#include "gen.h"
#include "tinygen.h"
#include "os.h"   /* the worker threads of gen/program.c */
#include <assert.h>
#include <math.h>

#include "gen/state.c"
#include "gen/expr.c"
#include "gen/stmt.c"
#include "gen/builtins.c"
#include "gen/effects.c"
#include "gen/program.c"
