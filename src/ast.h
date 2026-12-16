/* The flat AST. Nodes live in one global array; children are node ids in a/b, or a range
 * of node ids in `extra` (a = start, b = count). Nodes are appended after their children. */
#ifndef PMR_AST_H
#define PMR_AST_H
#include "common.h"

enum { FN_ORDINARY, FN_BUILTIN, FN_DECL, FN_IMPL };  /* N_FN.aux; FN_IMPL stores its qualifier token at a + 5 */

enum {
	N_NONE,      /* the none literal; its optional type comes from context */
	/* declarations */
	N_FN,        /* tok=name; a=extra[params_start, params_n, ret_type, body, lazy]; F_EXPORTFN stores the export StrId (or NONE) at a + 5; b=the type token of fn Type.name, else 0; aux: FN_* */
	N_PARAM,     /* tok=name; a=type, b=default expr; flags: F_MUT (mut x: T, a writable copy); F_OWN is written but an error: the type says own */
	N_STRUCT,    /* tok=name; a,b = fields list; flags F_OWN, F_PACKED; aux 1: #builtin, no fields */
	N_FIELD,     /* tok=name; a=type */
	N_ENUM,      /* tok=name; a,b = variants list; flags F_OWN */
	N_VARIANT,   /* tok=name; a=payload type (NONE), b=fields list start (extra) with aux=count, flags F_HASFIELDS */
	N_ERROR,     /* tok=name; a,b = fields list; flags F_OWN */
	N_ERRSET,    /* tok=name; a,b = member type list */
	N_STATIC,    /* tok=name; a=init, b=type or NONE; flags F_MUT */
	N_EXTERN,    /* tok=name; a=extra[params_start, params_n, ret_type, link_name_str] */
	N_IMPORT,    /* tok=string; aux: has alias; b=alias StrId or NONE */
	/* types */
	N_TY_NAME,   /* tok=first name tok; a=qualifier module StrId or NONE; b=extra[nnames, names..., nargs, args...]; flags F_OWN: written own T */
	N_TY_RESOLVED, /* compiler-generated concrete type: a=TypeId */
	N_TY_NUM,    /* aux=numeric kind */
	N_TY_PTR,    /* a=pointee; flags F_MUT; b = 1 + StrId of a mutability parameter (*m T), 0 when none */
	N_TY_OPT,    /* a=inner */
	N_TY_ANON,   /* a,b = fields */
	N_TY_TEXT,   /* #text: an inline text template parameter */
	N_TY_BLOCK,  /* a=extra[params_start, params_n, ret] */
	N_TY_RESULT, /* a=first type, b=error type (N_TY_ERRSET for several); all-error operands form a set */
	N_TY_ERRSET, /* a,b = list of error types after the first | */
	N_TY_FIXED,  /* [N]T: a=element type, b=count expression (integer literal or ALL_CAPS name) */
	N_TY_ANY,    /* aux 0 #any, aux 1 `...`: only in #builtin fn declarations in std */
	N_TY_FN,     /* *fn(params) -> R: a=extra[params_start, params_n, ret]; params are N_PARAM nodes, aux 1 when written without a name */
	N_TY_BIT,    /* a mutability argument in a type list: aux BIT_RO, BIT_MUT, or BIT_PARAM: a mutability parameter named a (StrId) */
	N_TY_UINT_BITS, /* #uint_for_bits(N): a=count expression, the smallest of u8 u16 u32 u64 that holds N bits */
	N_LIBRARY,   /* #library, #framework, #c_source or #js_source (aux: a LIB_*): a=name StrId, b=extra[n, key, value...] */
	/* statements */
	N_BLOCK,     /* a,b = statements */
	N_LET,       /* tok=name; a=init, b=type or NONE; flags F_MUT, F_OWN (let own) */
	N_SET,       /* aux=op token; a=place, b=value; flags F_OWN */
	N_IF,        /* a=cond; b=extra[then, else]; then/else are blocks, exprs or statements; flags F_THENFORM */
	N_IFLET,     /* tok=name; a=extra[value, then, else, else_bind_tok]; flags F_OWN */
	N_MATCH,     /* a=scrutinee; b=extra[type, narms, arms..., let]; flags F_OWN. let: as for N_IFAS */
	N_ARM,       /* tok=variant name or else tok; aux: 1 if else; a=body; flags F_ARMSHARED, F_ARMJOIN */
	N_IFAS,      /* a=scrutinee; b=extra[type, then, else, guard, let]; flags F_OWN. let: the N_LET of if let k = x as V, whose k is the scrutinee, else NONE */
	N_LOOP,      /* a=body; b=label StrId or NONE */
	N_WHILE,     /* a=cond, b=extra[body, label] */
	N_FOR,       /* a=extra[nvars, var toks..., iter, body, label] */
	N_BREAK,     /* b=label StrId or NONE */
	N_CONTINUE,  /* b=label StrId or NONE */
	N_RETURN,    /* a=value or NONE */
	N_EXPRSTMT,  /* a=expr */
	/* expressions */
	N_INT, N_FLOAT,  /* a=index into nums */
	N_STR,       /* a=StrId */
	N_EMBED,     /* #embed("file"): a=its entry in embeds; a read-only Slice[u8] over them */
	N_CHAR,      /* a=index into nums */
	N_BOOL,      /* aux=value */
	N_IDENT,     /* tok=name, a=StrId */
	N_QUAL,      /* a=module StrId, b=name StrId; tok=name tok */
	N_TYPEREF,   /* a=type node (N_TY_NAME); a Camel path used as a value: constructor or variant */
	N_CALL,      /* a=callee, b=extra[nargs, args...]; flags F_TARGS: then ntargs, type nodes... follow the args */
	N_DOTCALL,   /* tok=name; a=receiver; b=extra[nargs, args...]; F_TARGS as for N_CALL */
	N_FIELDX,    /* tok=name; a=base */
	N_INDEX,     /* a=base, b=index */
	N_BIN,       /* aux=op token; a,b */
	N_UN,        /* aux=op token (T_MINUS, T_NOT, T_TILDE); a */
	N_ADDR,      /* a=place; flags F_MUT; b = 1 + StrId of a mutability parameter (&m x), 0 when none */
	N_DEREF,     /* a=ptr */
	N_MARK,      /* aux: MARK_OWN / MARK_MUT; a=expr; b = 1 + StrId of a mutability parameter (m x), 0 when none */
	N_NAMED,     /* tok=name; a=expr */
	N_ORELSE,    /* a=value; b=extra[kind, bind tok, rhs] */
	N_BLOCKEXPR, /* a=extra[nparams, param toks..., body] */
	N_IS,        /* x as V outside an if's own test: a=type, b=expr; aux: the tag */
	N_CAST,      /* a=type, b=expr; aux: a CAST_* */
	N_CALLER_LOCATION,   /* #caller_location: the calling line, as a parameter default */
	N_UNSAFE,    /* a=call */
	N_ALLOC,     /* a=call; explicit OS allocation effect */
	N_ARRAYLIT,  /* a,b = elements */
	N_ANONLIT,   /* a,b = named args */
	N_LIST,      /* a,b = items (module top level) */
	N_SIZEOF,    /* a=type; aux 1: #typeid(T), the type's number instead of its size; 2: #enum_count(T) */
	N_FIXEDLIT,  /* [N]T(fill = x) or [N]T[a, b, c]: a=N_TY_FIXED node, b=extra[kind 0 fill/1 list, n, items...] */
	N_USE,       /* use a, b: tok=use; a=extra start of the module name tokens, b=count. A declaration or a statement */
	N_VSWITCH,   /* the { cases } of if x == { ... }, only until parse_if lowers it: a=extra[npat, pats..., body]*, b=else, aux=ncases */
	N_COUNT
};

/* Node.flags: eight bits, so a flag that only some kinds of node carry shares its bit with one of other kinds */
enum {
	F_OWN = 1, F_MUT = 2, F_PACKED = 4, F_PUB = 8, F_HASFIELDS = 16,
	F_DUMP = 32,        /* on any expression node: #dump was written before it, see parse_primary. Shared with nothing */
	F_TARGS = 64,       /* N_CALL, N_DOTCALL: type arguments follow the argument record */
	F_UNSAFEFN = 128,   /* N_FN: declared #unsafe fn; N_STATIC, N_SET, N_UNSAFE: the #unsafe mark of a global let mut */
};
#define F_ALLOCFN F_TARGS   /* N_FN, N_EXTERN, N_TY_FN: declared #alloc fn */
#define F_EXPORTFN F_PACKED /* N_FN: declared #export or #export("name"); export StrId (or NONE) is at a + 5 */
#define F_THENFORM F_PUB    /* N_IF, N_IFAS, N_IFLET: written if c then arm [else arm]: as a statement, each arm leaves */
enum { MARK_OWN = 1, MARK_MUT = 2 };
/* aux of an N_CAST: #cast, #bitcast, the checked u8(x), Color(n) the checker makes of a call, #tag(x) */
enum { CAST_PLAIN, CAST_BITS, CAST_CHECKED, CAST_VARIANT, CAST_TAG };
/* aux of an N_LIBRARY: #library, #framework, #c_source, #js_source */
enum { LIB_LIBRARY, LIB_FRAMEWORK, LIB_C_SOURCE, LIB_JS_SOURCE };
/* aux of an N_TY_BIT: a mutability parameter's name, ro, mut */
enum { BIT_PARAM, BIT_RO, BIT_MUT };
/* N_ARM, on each variant of an arm that names several (A, B => ...): the value is not narrowed there */
#define F_ARMSHARED F_PACKED
/* N_ARM: A of A, B => ..., which has an empty block for a body and runs the next arm's */
#define F_ARMJOIN F_HASFIELDS
/* Explicit let _ = expr evaluates its initializer without declaring a local. */
#define F_DISCARD F_PACKED   /* N_LET, N_STATIC: evaluate the initializer without binding a name */
#define F_RECVMUT F_HASFIELDS   /* N_MARK: the mut of `mut x.f()`, moved onto the receiver x: &mut x for a value, mut p for a pointer */
#define CALL_ISTR 1   /* aux of an N_CALL the parser made from "a ${x}": the fmt builtin, whatever fmt names here */
#define CALL_FIELDS 2   /* aux of an N_CALL: Point.with_fields(x = 1, y = 2), the struct built field by field, whatever fn Point does */
/* a binding token written as `mut name` in a for, a block, or if let */
#define MUT_BIT 0x80000000u
/* on a name in a generic's parameter record [n, StrId...]: a mutability parameter, [T, m], bound to mut or ro */
#define TPARAM_MUT   0x80000000u
#define TPARAM_PLAIN 0x40000000u
#define TPARAM_OWN   0x20000000u
#define TPARAM_NAME  0x1fffffffu
enum { ORELSE_EXPR, ORELSE_BLOCK };

/* 16 bytes, four to a cache line */
typedef struct { u8 kind; u8 flags; u16 aux; u32 tok; u32 a, b; } Node;
typedef char node_is_16_bytes[sizeof(Node) == 16 ? 1 : -1];

typedef VEC(Node) VecNode;
extern VecNode nodes;
extern VecU32 extra;
extern VecU32 case_checks;   /* if x == { }: [panic call or else body, a read of x, cases rec, ncase | CASE_HAS_ELSE] each, its coverage checked once typed */
#define CASE_HAS_ELSE 0x80000000u

/* ---- the parser (parse.c) ---- */
u32 parse_module(u32 mod);
u32 parse_lazy_body(u32 tok);   /* lazy std: a function body skipped at parse time, parsed at its first use */
extern int parsed_use;   /* some file has a use: without one, the checker never looks at uses */
/* generic declarations: their type parameters, and where their tokens start, so an
   instantiation can parse them again into fresh nodes */
int generic_params(u32 decl_node, u32 *rec, u32 *first_tok);
void parse_set_bits(u32 rec);   /* the mutability parameters of record rec are in scope for the next lazy body; NONE for none */
u32 reparse_decl(u32 first_tok);
extern int parse_no_embed;
int is_file(const char *path);   /* load.c: a regular file is there; #js_source asks */
/* #embed files, one entry per file (load.c). The front end never reads the bytes. */
typedef struct { char *path, *bytes; u32 len; u64 dev, ino; } Embed;
typedef VEC(Embed) VecEmbed;
extern VecEmbed embeds;
u32 embed_add(const char *path);              /* NONE when the file cannot be read */
const char *embed_bytes(u32 e, u32 *len);     /* read on the first call; NUL-terminated */
/* a then-form if: its if, its then, the last token of the then arm; its else and the last token of the else arm, or NONE */
typedef struct { u32 if_tok, then_tok, then_end, else_tok, else_end; } ThenSpan;
typedef VEC(ThenSpan) VecThenSpan;
extern int parse_then_spans;
extern VecThenSpan then_spans;
/* The formatter keeps the parser's decisions for tokens that have more than one layout. */
enum LayoutRole { LAYOUT_PLAIN, LAYOUT_TYPE_ARGUMENTS, LAYOUT_FIXED_ARRAY, LAYOUT_BLOCK_PARAMETERS, LAYOUT_MUTABILITY, LAYOUT_VALUE_CASES, LAYOUT_INFIX, LAYOUT_TYPE_PREFIX, LAYOUT_NAMED_ARG };
static inline int is_numeric_kw(int k) { return k >= T_INT_T && k <= T_BOOL_T; }
int binary_tier(int kind);
void parse_cache_set(u8 *memory, size_t bytes);
void parse_cache_forget(void);
void parse_cache_begin(void);
u32 parse_cache_reused(void);
void parse_loaded_file(u32 mi);
void parse_marks(u32 *nn, u32 *ne, u32 *ng);
void parse_truncate(u32 nn, u32 ne, u32 ng);

/* ---- a node's parts, by id ---- */
#define NK(n) (nodes.v[n].kind)
#define NA(n) (nodes.v[n].a)
#define NB(n) (nodes.v[n].b)
/* the let that if let k = x as V carries, NONE for if x as V; n: an N_IFAS or an N_MATCH */
#define AS_LET(n) (extra.v[NK(n) == N_IFAS ? NB(n) + 4 : NB(n) + 2 + extra.v[NB(n) + 1]])
#define NT(n) (nodes.v[n].tok)
#define NF(n) (nodes.v[n].flags)
#define NX(n) (nodes.v[n].aux)
#define TOKSTR(t) (tok_val.v[t])

#endif
