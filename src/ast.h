/* The flat AST. Nodes live in one global array; children are node ids in a/b, or a range
 * of node ids in `extra` (a = start, b = count). Nodes are appended after their children. */
#ifndef PMR_AST_H
#define PMR_AST_H
#include "common.h"

enum {
	N_NONE,
	/* declarations */
	N_FN,        /* tok=name; a=extra[params_start, params_n, ret_type, body]; aux 1: #builtin, body is NONE */
	N_PARAM,     /* tok=name; a=type, b=default expr; flags: F_OWN (own x: own T), F_MUT (mut x: T, a writable copy) */
	N_STRUCT,    /* tok=name; a,b = fields list; flags F_OWN, F_PACKED; aux 1: #builtin, no fields */
	N_FIELD,     /* tok=name; a=type */
	N_UNION,     /* tok=name; a,b = variants list; flags F_OWN */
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
	N_TY_PTR,    /* a=pointee; flags F_MUT */
	N_TY_OPT,    /* a=inner */
	N_TY_ANON,   /* a,b = fields */
	N_TY_BLOCK,  /* a=extra[params_start, params_n, ret] */
	N_TY_RESULT, /* T or E: a=ok type, b=error type */
	N_TY_FIXED,  /* [N]T: a=element type, b=count expression (integer literal or ALL_CAPS name) */
	N_TY_ANY,    /* aux 0 #any, aux 1 `...`: only in #builtin fn declarations in std */
	N_TY_FN,     /* *fn(params) -> R: a=extra[params_start, params_n, ret]; params are N_PARAM nodes, aux 1 when written without a name */
	N_LIBRARY,   /* #library, #framework (aux 1) or #c_source (aux 2): a=name StrId, b=extra[n, key, value...] */
	/* statements */
	N_BLOCK,     /* a,b = statements */
	N_LET,       /* tok=name; a=init, b=type or NONE; flags F_MUT, F_OWN (let own) */
	N_SET,       /* aux=op token; a=place, b=value; flags F_OWN */
	N_IF,        /* a=cond; b=extra[then, else]; then/else are blocks, exprs or statements */
	N_IFLET,     /* tok=name; a=extra[value, then, else, else_bind_tok]; flags F_OWN */
	N_MATCH,     /* a=scrutinee; b=extra[type, narms, arms...]; flags F_OWN */
	N_ARM,       /* tok=variant name or else tok; aux: 1 if else; a=body */
	N_IFAS,      /* a=scrutinee; b=extra[type, then, else]; flags F_OWN */
	N_LOOP,      /* a=body; b=label StrId or NONE */
	N_WHILE,     /* a=cond, b=extra[body, label] */
	N_FOR,       /* a=extra[nvars, var toks..., iter, body, label] */
	N_ARENA,     /* a=body; aux 1: an expression, its block's last value moves out to the arena around it */
	N_BREAK,     /* b=label StrId or NONE */
	N_CONTINUE,  /* b=label StrId or NONE */
	N_RETURN,    /* a=value or NONE */
	N_EXPRSTMT,  /* a=expr */
	/* expressions */
	N_INT, N_FLOAT,  /* a=index into nums */
	N_STR,       /* a=StrId */
	N_EMBED,     /* #embed("file"): a=StrId of the file's bytes; a Str like N_STR, never a format string */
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
	N_ADDR,      /* a=place; flags F_MUT */
	N_DEREF,     /* a=ptr */
	N_MARK,      /* aux: MARK_OWN / MARK_MUT; a=expr */
	N_NAMED,     /* tok=name; a=expr */
	N_IFEXPR,    /* unused: N_IF doubles as expression */
	N_ORELSE,    /* a=value; b=extra[kind, bind tok, rhs] */
	N_BLOCKEXPR, /* a=extra[nparams, param toks..., body] */
	N_CAST,      /* a=type, b=expr; aux: 0 #cast, 1 #bitcast, 2 checked u8(x) */
	N_HERE,
	N_UNSAFE,    /* a=call */
	N_ARRAYLIT,  /* a,b = elements */
	N_ANONLIT,   /* a,b = named args */
	N_LIST,      /* a,b = items (module top level) */
	N_SIZEOF,    /* a=type */
	N_FIXEDLIT,  /* [N]T(fill = x) or [N]T[a, b, c]: a=N_TY_FIXED node, b=extra[kind 0 fill/1 list, n, items...] */
	N_USE,       /* use a, b: tok=use; a=extra start of the module name tokens, b=count. A declaration or a statement */
	N_VSWITCH,   /* the { cases } of if x == { ... }, only until parse_if lowers it: a=extra[npat, pats..., body]*, b=else, aux=ncases */
	N_IN,        /* in(dest) e: tok=in; a=dest, b=e. e allocates in the arena dest's memory is in */
	N_COUNT
};

enum { F_OWN = 1, F_MUT = 2, F_PACKED = 4, F_PUB = 8, F_HASFIELDS = 16, F_INLINE = 32, F_TARGS = 64, F_UNSAFEFN = 128 /* N_FN: declared #unsafe fn; N_STATIC, N_SET, N_UNSAFE: the #unsafe mark of a global let mut */ };
enum { MARK_OWN = 1, MARK_MUT = 2 };
#define F_RECVMUT F_HASFIELDS   /* N_MARK: the mut of `mut x.f()`, moved onto the receiver x: &mut x for a value, mut p for a pointer */
#define CALL_ISTR 1   /* aux of an N_CALL the parser made from "a ${x}": the fmt builtin, whatever fmt names here */
/* a binding token written as `mut name` in a for, a block, or if let */
#define MUT_BIT 0x80000000u
enum { ORELSE_EXPR, ORELSE_BLOCK };

typedef struct { u8 kind; u8 flags; uint16_t aux; u32 tok; u32 a, b; } Node;

typedef VEC(Node) VecNode;
extern VecNode nodes;
extern VecU32 extra;
extern VecU32 case_checks;   /* if x == { } with no else: [panic call, a read of x, cases rec, ncase] each, its coverage checked once typed */

u32 parse_module(u32 mod);
u32 parse_lazy_body(u32 tok);   /* lazy std: a function body skipped at parse time, parsed at its first use */
extern int parse_lazy_std;
extern int parsed_use;   /* some file has a use: without one, the checker never looks at uses */
/* generic declarations: their type parameters, and where their tokens start, so an
   instantiation can parse them again into fresh nodes */
int generic_params(u32 decl_node, u32 *rec, u32 *first_tok);
u32 reparse_decl(u32 first_tok);
extern int parse_no_embed;
void parse_marks(u32 *nn, u32 *ne, u32 *ng);
void parse_truncate(u32 nn, u32 ne, u32 ng);

#define NK(n) (nodes.v[n].kind)
#define NA(n) (nodes.v[n].a)
#define NB(n) (nodes.v[n].b)
#define NT(n) (nodes.v[n].tok)
#define NF(n) (nodes.v[n].flags)
#define NX(n) (nodes.v[n].aux)
#define TOKSTR(t) (tok_val.v[t])

#endif
