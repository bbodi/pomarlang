/* Types, declarations, and the side tables the checker fills for the code generator.
 * types.c holds the type table; everything else here is check.c's. */
/* The short names check.c, gen.c and pomarc.c use for the same things throughout:
 *   n    a node id            t    a TypeId              d    a declaration, an index into decls
 *   a    an argument's node   tok  a token index         m    a module, an index into mods
 *   ty   a Type *             dd   a Decl *              s    a Sig * or its index, sp a SigParam *
 * NK(n), NA(n), NB(n), NT(n), NF(n) and NX(n) are node n's kind, a, b, token, flags and aux (ast.h);
 * TK(t) is type t's kind. */
#ifndef PMR_SEMA_H
#define PMR_SEMA_H
#include "ast.h"

/* ---- types (types.c) ---- */
typedef u32 TypeId;

enum {
	TY_BAD, TY_NOTHING, TY_NEVER, TY_BOOL,
	TY_I8, TY_I16, TY_I32, TY_I64, TY_U8, TY_U16, TY_U32, TY_U64, TY_F32, TY_F64,
	TY_NONE_LIT,  /* `none` before the context gives it a type */
	TY_STR, TY_STRING, TY_PTR, TY_ARRAY, TY_MAP, TY_OPT, TY_RESULT,
	TY_STRUCT, TY_ENUM, TY_ERRSET, TY_BLOCK, TY_TEXT,
	TY_TPARAM,    /* a type parameter's placeholder while inferring: a = its index */
	TY_FIXED,     /* [N]T, a plain value stored inline: a = element, b = N, fields = first token */
	TY_THREAD,    /* Thread[R] of std/thread.pmr: a = result; the address of the runtime's record, own */
	TY_CHANNEL,   /* Channel[T]: a = message; the address of the runtime's channel */
	TY_SLICE,     /* Slice[T, m] of std/array.pmr: a = element, b = 1 when the elements are writable (ptr is *mut T);
	                 { ptr, len }, a view of someone else's buffer */
	TY_FNPTR,     /* *fn(params) -> R: the address of a plain function; fields = params (offset: own), b = result; 8 bytes */
	TY_BIT,       /* a mutability argument, the fixed types ro and mut (a = 1): only in the argument lists of instances */
};

/* Type.flags. type_layout works out the first three from a type's parts */
enum {
	TF_OWN = 1,          /* must be consumed: declared own, or holds a part that is */
	TF_HOLDS_MEM = 2,    /* holds an address somewhere: a pointer, a Str, a container */
	TF_HAS_MUT = 4,      /* holds a *mut somewhere */
	TF_PACKED = 8,       /* a #packed struct */
	TF_ERROR = 16,       /* a struct declared with error */
	TF_VARIANT = 32,     /* the struct of an enum's variant: a = the enum, b = the variant's index */
	TF_ENUMLIKE = 64,    /* an enum whose variants have no payload */
	TF_DONE = 128,       /* laid out: size, align and the flags are final */
	TF_BUSY = 256,       /* being laid out: meeting it again is a cycle */
	TF_DECLOWN = 512,    /* declared own */
	TF_ALLOC = 1024,     /* a *#alloc fn */
	TF_NOCOPY = 2048,    /* cannot be copied by value: NoCopy, or holds a part that is */
	TF_UNFILLED = 4096,  /* a declared struct, enum or error set whose fields are not resolved yet: no layout before */
	TF_UNSAFE = 8192,    /* a *#unsafe fn: each call through it needs #unsafe */
};

typedef struct {
	u8 kind;
	u16 flags;
	u32 count;        /* fields, variants, members, block params */
	u32 size, align;
	TypeId a, b;      /* ptr: pointee, mut; array: elem; map: key, val; opt: inner; result: ok, err;
	                     variant struct: parent enum, variant index; block: -, ret */
	u32 fields;       /* index into tfields */
	u32 decl;         /* declaring decl for nominal types */
	StrId name;
	u32 tag;          /* global tag of an error struct */
	u32 payload_off;  /* enums, optionals, results, error sets */
	u32 targs;        /* an instance of a generic type: extra[n, TypeId...] */
} Type;

/* priv: a field of a struct declaration without pub, visible only inside the declaring module */
typedef struct { StrId name; TypeId type; u32 offset; u32 tok; u8 priv; } TField;

typedef VEC(Type) VecType;
typedef VEC(TField) VecTField;
extern VecType types;
extern VecTField tfields;
/* a type's kind, by id, as NK(n) is a node's */
#define TK(t) (types.v[t].kind)

/* fixed type ids, created first */
enum { TYPE_BAD = 0, TYPE_NOTHING, TYPE_NEVER, TYPE_BOOL, TYPE_I8, TYPE_I16, TYPE_I32, TYPE_INT,
       TYPE_U8, TYPE_U16, TYPE_U32, TYPE_U64, TYPE_F32, TYPE_F64, TYPE_NONELIT, TYPE_STR, TYPE_STRING, TYPE_TEXT,
       TYPE_BITRO, TYPE_BITMUT, TYPE_NOCOPY, TYPE_FIXED_COUNT };
extern TypeId sourceloc_type;   /* std/core.pmr's SourceCodeLocation, found by the checker; TYPE_BAD without it */
extern TypeId ordering_type;    /* std/core.pmr's Ordering, what an op::cmp returns; TYPE_BAD without it */
extern u32 sourceloc_file_off, sourceloc_line_off;   /* check.c */
/* the generic prelude structs every Array[T], Slice[T], Map[K, V], String, Thread[R] and Channel[T] stands for */
extern u32 array_decl, slice_decl, map_decl, string_decl, thread_decl, channel_decl;

void types_init(void);
TypeId type_ptr(TypeId to, int mut);
TypeId type_ptr_bit(TypeId to, u32 index);   /* a pattern while inferring: *m T whose mutability parameter (index) is not bound yet; b = 2 + index */
TypeId type_array(TypeId elem);
TypeId type_slice(TypeId elem, u32 mut);   /* mut: 0 read-only elements, 1 writable, 2 + k a mutability parameter not bound yet */
TypeId unchecked_slice_inner(TypeId t);   /* the Slice field of std/array's UncheckedSlice, or NONE */
TypeId type_fixed(TypeId elem, u32 n, u32 tok);
TypeId type_map(TypeId k, TypeId v);
TypeId type_thread(TypeId result);
TypeId type_channel(TypeId msg);
void type_seed_fields(TypeId t);   /* the private fields of an Array or Map type, from the prelude declaration */
TypeId type_tparam(u32 index);
TypeId type_opt(TypeId t);
TypeId type_result(TypeId ok, TypeId err);
TypeId type_new(int kind, StrId name);
void type_layout_slow(TypeId t, u32 tok);
/* most calls find the type laid out already: that test stays inline, at the caller */
static inline void type_layout(TypeId t, u32 tok) { if (!(types.v[t].flags & TF_DONE)) type_layout_slow(t, tok); }
extern int type_cycle;   /* a type contains itself by value: a walk over its fields would not end */
const char *type_str(TypeId t);
void type_str_pair(TypeId a, TypeId b, const char **sa, const char **sb);   /* as type_str; with modules when both read the same */
const char *type_str_bare(TypeId t);   /* no own prefix on the outermost name */
int type_is_int(TypeId t);
int type_is_float(TypeId t);
int type_is_num(TypeId t);
int type_is_signed(TypeId t);
int type_bits(TypeId t);
int type_is_scalar(TypeId t);   /* lives in a register */
int type_opt_niche(TypeId t);   /* ?*T, ?*fn: the pointer itself, none is null */
int type_is_own(TypeId t);
int type_is_nocopy(TypeId t);
TypeId type_strip_mut(TypeId t);
int type_payloadless(TypeId t); /* payload-less enum */
u32 type_tag_size(TypeId t);    /* 1 for ?T, T or E and an enum of up to 256 variants, else 4 */
TypeId num_type_of_kw(int numkind);
int errset_contains(TypeId set, TypeId member); /* member: error struct or set */
TypeId tfield_type(TypeId st, StrId name, u32 *offset, int *index);

/* ---- build switches (check.c) ---- */
/* pomar test: the build has no fn main to run; the entry runs the test_ functions of the _test files */
extern int test_build;
extern VecU32 test_decls;
extern VecU32 test_err_ops;   /* beside test_decls: how a failing Nothing | E test prints E, else NONE */
extern int lib_build;          /* --shared or --archive: at least one #export or main required */
extern VecU32 export_decls;    /* #export fn declarations, in decl order */
/* build::flag: the --flag names themselves are the loader's (load.h) */
extern VecU32 build_flags_asked;   /* the names build::flag calls ask for, StrIds: a --flag none asks for is a warning */
int build_flag_call(u32 n);        /* a checked build::flag("name") call: 1 when --flag name was given */

/* ---- declarations and signatures: the tables are types.c's, check.c fills them ---- */
enum { D_FN, D_EXTERN, D_TYPE, D_STATIC, D_IMPORT, D_LOCAL, D_PARAM, D_BLOCKPARAM };
enum {
	DF_PUB = 1,
	DF_MUT = 2,           /* a global or local let mut, a mut binding, an own parameter */
	DF_RO = 4,            /* a global let, or a local binding that is not mut */
	DF_INLINE = 8,        /* fn: has a #block or #text parameter, so its body is expanded at every call */
	DF_BORROW = 16,       /* local: binds an own value it does not own, so it cannot consume it */
	DF_OWNPARAM = 32,     /* param: its type is own */
	DF_CHECKED = 64,      /* static: its type is known */
	DF_BUSY = 128,        /* static: being checked, meeting it again is a global that depends on itself */
	DF_GENERIC = 256,     /* has type parameters: only its instances are checked and generated */
	DF_INSTANCE = 512,    /* an instance of a generic function */
	DF_STACKPTR = 1024,   /* local: may hold the address of a local's stack memory */
	DF_BUILTIN = 2048,    /* fn: #builtin, no body; aux2 is the builtin id the compiler runs for it */
	DF_HIDES_FN = 4096,   /* local: a call of the function it hides was reported, once */
	DF_CONSTBUF = 8192,   /* local aliases a read-only constant list buffer */
	DF_PRIVOP = 16384,    /* fn: a private hook implementation */
	DF_READ = 32768,      /* local or param: named somewhere after its let, other than as the target of set x = v */
	DF_ADDR_TAKEN = 1u << 16, /* local or param: a use needs addressable storage */
	DF_SYNTH = 1u << 17,      /* local: the checker made it, for a narrowed own value: never unused */
	DF_FIXEDSIG = 1u << 18,   /* fn: its address is taken, so the *fn type fixes its parameters */
	DF_WRITTEN = 1u << 19,    /* local: set x = v overwrote it, which is no read */
	DF_LOOPCOPY = 1u << 20,   /* local: the x of `for mut x in a`, the loop's copy of an element: written through, never itself */
	DF_LOOPCOPY_PTR = 1u << 21,   /* local: a DF_LOOPCOPY whose container is a pointer, so its slot loop is for mut p in mut a */
};
enum {
	IMPORT_NAMED = 1,   /* the module is named somewhere: os::, use os */
	IMPORT_CLASH = 2,   /* another declaration has its name, which was the error: what follows from it stays unsaid */
};
typedef struct {
	u8 kind;
	u8 shared;   /* fn: other functions of its module have its name, each for another first parameter type */
	u16 mod;
	u32 flags;
	u32 hook;    /* #impl target declaration; NONE for an ordinary declaration */
	StrId name;
	u32 node;
	TypeId type;
	u32 aux;    /* fn/extern: sig; import: module; local: path root */
	u32 aux2;   /* #builtin: id; #decl: signature; #impl: type bindings; import: IMPORT_ bits */
	u32 tok;
} Decl;
typedef VEC(Decl) VecDecl;
extern VecDecl decls;
/* What a lookup gives for a name: the index of its declaration, NONE when there is none, or DECL_REPORTED
   when there is none and the lookup has said why, so the caller reports nothing more. */
#define DECL_REPORTED (NONE - 1)

typedef struct { StrId name; TypeId type; u8 own; u32 def; u32 tok; u32 decl; u8 mut; } SigParam;   /* mut: a writable copy of a plain value */
typedef struct {
	u32 pstart, np;
	TypeId ret;
	u32 node, decl;
	u32 local_first, local_end;   /* decl range of params and locals, for inline expansion */
	u8 is_inline, is_extern, is_unsafe, is_alloc, is_export;
	StrId link;
} Sig;
typedef VEC(SigParam) VecSigParam;
typedef VEC(Sig) VecSig;
extern VecSigParam sparams;
extern VecSig sigs;

/* ---- builtins: one id per function the compiler supplies the code for ---- */
enum {
	BI_NONE,
	BI_PUSH, BI_POP, BI_LEN, BI_CAP, BI_CLEAR, BI_GET, BI_SWAP_REMOVE, BI_SLICE,
	BI_LAST, BI_CONSUME, BI_DRAIN, BI_RESIZE, BI_INSERT_AT, BI_REMOVE_AT,
	BI_PUT, BI_FETCH_PUT, BI_HAS, BI_REMOVE, BI_GET_PTR,
	BI_EQUAL, BI_STARTS_WITH, BI_ENDS_WITH, BI_INDEX_OF, BI_PUSH_STR, BI_AS_STR, BI_WRITE, BI_PARSE_INT, BI_PARSE_FLOAT,
	BI_TRIM, BI_STR_AS_BYTES,
	BI_PRINT, BI_PRINTLN, BI_EPRINTLN, BI_FMT, BI_PANIC, BI_ASSERT, BI_CLONE, BI_FORGET,
	BI_SOME, BI_REPLACE, BI_TAKE_VALUE, BI_MOVE_OUT,
	BI_MIN, BI_MAX, BI_ABS, BI_CLAMP,
	BI_SQRT, BI_SIN, BI_COS, BI_TAN, BI_ATAN2, BI_FLOOR, BI_CEIL, BI_ROUND, BI_POW, BI_EXP, BI_LOG,
	BI_ASIN, BI_ACOS, BI_ATAN, BI_LOG2, BI_HYPOT, BI_FMOD, BI_SORT, BI_SORT_BY,
	BI_WRAPPING_ADD, BI_WRAPPING_SUB, BI_WRAPPING_MUL, BI_POPCOUNT, BI_CTZ, BI_CLZ,
	/* iteration */
	BI_EACH, BI_EACH_INDEXED, BI_RANGE, BI_SPLIT,
	/* reached only through a #builtin fn declaration in std: never a name in source */
	BI_WITH_CAP, BI_WITH_LEN, BI_PTR, BI_FROM_PTR, BI_AS_BYTES, BI_AS_BYTES_MUT, BI_BYTE_SIZE,
	/* the mem:: namespace (move_out is above): names are "mem::at" and so on, never identifiers */
	BI_MEM_AT, BI_MEM_WRITE,
	/* std/thread.pmr */
	BI_THREAD_SPAWN, BI_THREAD_JOIN, BI_THREAD_DETACH, BI_CHAN_MAKE, BI_CHAN_SEND, BI_CHAN_RECV, BI_CHAN_TRY_RECV, BI_CHAN_CLOSE, BI_CHAN_LEN, BI_CHAN_EACH,
	BI_BUILD_FLAG,   /* build::flag("name"): a constant */
	BI_ENSURE_CAP, BI_TRY_PUSH, BI_TRY_PUSH_STR, BI_TRY_INSERT_AT, BI_TRY_RESIZE, BI_TRY_PUT,
	BI_FREE,   /* free(xs, mut allocator) of a Map or an Array: the tables or the buffer go back */
	BI_DUMP, BI_DEBUGGER,   /* #dump e and #debugger: the parser makes these calls */
	BI_COUNT
};
extern const char *bi_names[];
/* the nodes #dump flagged (F_DUMP): pairs of node and its record in extra, [core::fmt, deref, then assert_record's] */
extern VecU32 dump_recs;

/* ---- side tables, one entry per node ---- */
enum {
	C_ADDR = 1,           /* pass the address of this place (implicit &) */
	C_NARROW = 2,         /* a narrowed local: aux >> 20 = payload offset */
	C_OPTCMP = 4,         /* o == v, o == some(v): an optional compared with a value, false when it is none */
	C_BUILTIN = 8,        /* node_ref is a builtin id */
	C_AUTODEREF = 16,     /* field access through a pointer */
	C_INLINE = 64,        /* call of an inline function */
	C_BLOCKCALL = 128,    /* call of a #block parameter */
	C_DOTREF = 256,       /* dot-call receiver taken by address */
	C_RO = 512,           /* a read-only value */
	C_TEMP = 1024,        /* an implicit address of a temporary */
	C_UNSAFE = 2048,
	C_CHECKED = 4096,     /* the checker's own mark: this node is already checked */
	C_USERIDX = 8192,     /* a deref the checker made from x[i] on a user type: *index(x, i) */
	C_FOLD = 1 << 20,     /* an untyped constant expression folded to one value: aux = index into nums */
	C_FNADDR = 1 << 21,   /* an identifier naming a function, used as a value: its address */
	C_FNCALL = 1 << 22,   /* a call through a *fn value: the callee is NA(n), aux = the argument record */
	C_IF_THEN = 1 << 23,  /* an if on a build constant (std/build) that is true: only the then-arm is made */
	C_IF_ELSE = 1 << 24,  /* ... that is false: only the else-arm */
	C_CAPTURE = 1 << 25,  /* a part of an assert's condition: gen keeps its value for the failure message */
	C_DIRECT = 1 << 26,   /* compiler-generated call: node_ref already identifies its declaration */
	C_CONV = 1 << 27,     /* the value is converted to another type: conv_of(n) */
	C_ALLOC_CALL = 1 << 28,      /* explicitly marked #alloc call */
	C_STATIC_LITERAL = 1 << 29,  /* read-only constant list backing */
};
extern u32 *node_type;    /* type of the expression */
extern u32 *node_ref;     /* resolved decl, or builtin id */
extern u32 *node_cfl;     /* C_* flags */
extern u32 *node_aux;     /* misc per node */
void sema_tables_grow(void);
void sema_tables_free(void);
extern U32Map import_targets;   /* per N_IMPORT node: the module it names (load.c) */
/* few nodes are converted (2% of a large program), so the target types are in a map and C_CONV says which have one */
TypeId conv_get(u32 n);
void conv_set(u32 n, TypeId t);
static inline TypeId conv_of(u32 n) { return (node_cfl[n] & C_CONV) ? conv_get(n) : NONE; }

/* ---- pomar check --fix (check/lint.c): the edits that answer its warnings, made while lint_fix_mode is set ---- */
/* text replaces the bytes start..end of the file mod; str_a and str_b are the checker's own */
typedef struct { u32 mod, start, end; char *text; u32 str_a, str_b; } LintFix;
typedef VEC(LintFix) VecLintFix;
extern int lint_fix_mode;
extern VecLintFix lint_fixes;

/* ---- the program (check.c) ---- */
extern u32 main_decl;
extern u32 main_err_op;   /* fn main() -> Nothing or E: how the entry prints E (a fmt_decl_for op), else NONE */
extern int check_need_main;   /* the main module must have fn main: not for the library */
extern int check_only;        /* pomar check accepts an exported entry point too */
/* Modules visible by bare name, in editor and ambiguity order. mem:: and op:: are qualified only.
   The loader writes the named slots directly, including on a reload. */
enum { PRE_STR, PRE_ARRAY, PRE_MAP, PRE_STRING, PRE_CORE, PRE_COUNT };
typedef struct { const char *name; StrId qualifier; u32 mod; } PreludeModule;
extern PreludeModule prelude_modules[PRE_COUNT];
#define prelude_mod        prelude_modules[PRE_STR].mod
#define prelude_array_mod  prelude_modules[PRE_ARRAY].mod
#define prelude_map_mod    prelude_modules[PRE_MAP].mod
#define prelude_string_mod prelude_modules[PRE_STRING].mod
#define prelude_core_mod   prelude_modules[PRE_CORE].mod
int is_prelude_mod(u32 m);
extern VecU32 fn_order;      /* fn decls to generate */
/* Summaries of checked functions, propagated to their callers during release C generation. */
enum {
	EF_WRITES_MEM = 1 << 0,       /* caller-visible memory or I/O */
	EF_READS_MUT_GLOBAL = 1 << 1, /* mutable global, atomic or foreign state */
	EF_MAY_TRAP = 1 << 2,         /* includes a possibly nonterminating call */
	EF_UNKNOWN_CALL = 1 << 3,
	EF_READS_INDIRECT = 1 << 4,   /* result may depend on memory behind an argument */
	EF_CAST_MUT = 1 << 5,         /* the type's read-only guarantee was bypassed */
	EF_ENV = 1 << 6,              /* depends on the frame address or floating-point environment */
	EF_PTR_CAST = 1 << 7,         /* casts a pointer to or from another type */
};
extern u32 pr_writer_type;   /* std/string's Writer: the type a print call builds its text through */
/* in a print record, instead of a core::fmt decl: the enum tag's name is printed, or a builtin type's text is made inline */
#define PR_NAME 0x80000000u
#define PR_BI 0x40000000u
enum { PR_STR = 1, PR_BOOL, PR_INT, PR_U64, PR_F64, PR_F32, PR_HEX, PR_QSTR, PR_FN, PR_OPAQUE, PR_TEXT };
/* PR_DEF | k: the k-th type of deffmt_types, printed by a function gen writes for it (pf<type>): a struct,
   an enum with payloads, an error set, ?T, T or E, an Array, a Slice, a [N]T or a Map without a core::fmt of its own */
#define PR_DEF 0x20000000u
extern VecU32 sort_cmps;   /* pairs: a sort, min, max or clamp call node, the op::cmp it orders by */
extern VecU32 opt_eqs;     /* pairs: an o == p or o == some(v) node, the op::eq that compares the values inside */
extern VecU32 key_ops;     /* triples: a Map key part with an op::eq, that op::eq, its op::hash: the key table calls them */
extern VecU32 deffmt_types, deffmt_first, deffmt_ops;   /* per k: the type, and where its parts' ops start in deffmt_ops */
extern u8 *deffmt_live;   /* per k, after prune_fns: a reached print uses it, so gen writes it */
/* how many parts a default-printed type has: fields, variants, ok and err, key and value, or the one inside */
static inline u32 deffmt_nparts(TypeId t) {
	int k = TK(t);
	return k == TY_STRUCT || k == TY_ENUM || k == TY_ERRSET ? types.v[t].count : k == TY_RESULT || k == TY_MAP ? 2 : 1;
}
/* an error or an error set */
static inline int type_is_error(TypeId t) { return (types.v[t].flags & TF_ERROR) || types.v[t].kind == TY_ERRSET; }
/* Nothing | E: a function that only fails. Reaching the end or a bare return succeeds (tag 0) */
static inline int type_void_result(TypeId t) { return types.v[t].kind == TY_RESULT && types.v[t].a == TYPE_NOTHING; }
void prune_fns(void);        /* drops the fns main and the tests never reach from fn_order */
extern VecU32 static_order;
extern u32 *fn_nodes;         /* per decl, after prune_fns: how many nodes its intervals hold, its size for codegen */
extern u8 *static_dead;       /* per decl, after prune_fns: a std global nothing live reads, not emitted */
int const_conv_ok(TypeId from, TypeId to);   /* a constant of type from converts to one of type to: gen's convert_const_bytes */
extern VecU32 module_init_order;  /* load.c: the modules, each after those it imports: the order their globals are set in */
extern VecU32 spawn_types;   /* the *fn types thread::spawn is called with: gen writes a thread entry per type */
void check_program(void);
int ffi_holds_ptr(TypeId t);   /* a type that crosses to C holds a pointer somewhere */
u32 builtin_decl_of_call(u32 call);   /* the std declaration a call of a builtin stands for, or NONE: for documentation and jump to definition */
StrId type_fn_name(StrId type, StrId function);
u32 prelude_type_decl(StrId name);
u32 declared_method(u32 scope, u32 type_decl, StrId name);
u32 module_lookup(u32 mod, StrId name);   /* decl or NONE */
StrId decl_node_name(u32 n);   /* a declaration node's name: Point.zero for fn Point.zero */
u32 qual_module(u32 mod, StrId name);     /* the module a qualifier names, the prelude's too, or NONE */

#endif
