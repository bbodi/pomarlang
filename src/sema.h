/* Types, declarations, and the side tables the checker fills for the code generator. */
#ifndef PMR_SEMA_H
#define PMR_SEMA_H
#include "ast.h"

typedef u32 TypeId;

enum {
	TY_BAD, TY_NOTHING, TY_NEVER, TY_BOOL,
	TY_I8, TY_I16, TY_I32, TY_I64, TY_U8, TY_U16, TY_U32, TY_U64, TY_F32, TY_F64,
	TY_NONE_LIT,  /* `none` before the context gives it a type */
	TY_STR, TY_STRING, TY_PTR, TY_ARRAY, TY_MAP, TY_OPT, TY_RESULT,
	TY_STRUCT, TY_UNION, TY_ERRSET, TY_BLOCK,
	TY_TPARAM,    /* a type parameter's placeholder while inferring: a = its index */
	TY_FIXED,     /* [N]T, a plain value stored inline: a = element, b = N, fields = first token */
	TY_POOL,      /* Pool(T) of std/pool.pmr: a = element; 56 bytes the runtime fills */
	TY_HANDLE,    /* Handle(T): a = element; one 64-bit word, slot index low, generation high */
	TY_THREAD,    /* Thread(R) of std/thread.pmr: a = result; the address of the runtime's record, own */
	TY_CHANNEL,   /* Channel(T): a = message; the address of the runtime's channel */
	TY_SLICE,     /* Slice(T) of std/array.pmr: a = element; { ptr, len }, a view of someone else's buffer */
	TY_FNPTR,     /* *fn(params) -> R: the address of a plain function; fields = params (offset: own), b = result; 8 bytes */
};

enum {
	TF_OWN = 1, TF_HOLDS_MEM = 2, TF_HAS_MUT = 4, TF_PACKED = 8, TF_ERROR = 16, TF_VARIANT = 32,
	TF_ENUMLIKE = 64, TF_DONE = 128, TF_BUSY = 256, TF_DECLOWN = 512,
};

typedef struct {
	u8 kind;
	uint16_t flags;
	u32 count;        /* fields, variants, members, block params */
	u32 size, align;
	TypeId a, b;      /* ptr: pointee, mut; array: elem; map: key, val; opt: inner; result: ok, err;
	                     variant struct: parent enum, variant index; block: -, ret */
	u32 fields;       /* index into tfields */
	u32 decl;         /* declaring decl for nominal types */
	StrId name;
	u32 tag;          /* global tag of an error struct */
	u32 payload_off;  /* enums, optionals, results, error sets */
	const void *tg;   /* unused */
	u32 targs;        /* an instance of a generic type: extra[n, TypeId...] */
} Type;

/* priv: a field of a struct declaration without pub, visible only inside the declaring module */
typedef struct { StrId name; TypeId type; u32 offset; u32 tok; u8 priv; } TField;

typedef VEC(Type) VecType;
typedef VEC(TField) VecTField;
extern VecType types;
extern VecTField tfields;

/* fixed type ids, created first */
enum { T_BAD_ID = 0, T_NOTHING_ID, T_NEVER_ID, T_BOOL_ID, T_I8_ID, T_I16_ID, T_I32_ID, T_INT_ID,
       T_U8_ID, T_U16_ID, T_U32_ID, T_U64_ID, T_F32_ID, T_F64_ID, T_NONELIT_ID, T_STR_ID, T_STRING_ID,
       T_FIXED_COUNT };
extern TypeId T_SOURCELOC;

void types_init(void);
TypeId type_ptr(TypeId to, int mut);
TypeId type_array(TypeId elem);
TypeId type_slice(TypeId elem);
TypeId type_fixed(TypeId elem, u32 n, u32 tok);
TypeId type_map(TypeId k, TypeId v);
TypeId type_pool(TypeId elem);
TypeId type_handle(TypeId elem);
TypeId type_thread(TypeId result);
TypeId type_channel(TypeId msg);
void type_seed_fields(TypeId t);   /* the private fields of an Array or Map type, from the prelude declaration */
extern u32 array_decl, slice_decl, map_decl, string_decl, pool_decl, handle_decl, thread_decl, channel_decl;   /* the generic prelude structs every Array(T) and Map(K, V) stands for */
TypeId type_tparam(u32 index);
TypeId type_opt(TypeId t);
TypeId type_result(TypeId ok, TypeId err);
TypeId type_new(int kind, StrId name);
void type_layout(TypeId t, u32 tok);
extern int type_cycle;   /* a type contains itself by value: a walk over its fields would not end */
const char *type_str(TypeId t);
const char *type_str_bare(TypeId t);   /* no own prefix on the outermost name */
int type_is_int(TypeId t);
int type_is_float(TypeId t);
int type_is_num(TypeId t);
int type_is_signed(TypeId t);
int type_bits(TypeId t);
int type_is_scalar(TypeId t);   /* lives in a register */
int type_is_own(TypeId t);
TypeId type_strip_mut(TypeId t);
int type_payloadless(TypeId t); /* payload-less enum */
TypeId num_type_of_kw(int numkind);
int errset_contains(TypeId set, TypeId member); /* member: error struct or set */
TypeId tfield_type(TypeId st, StrId name, u32 *offset, int *index);

/* pomar test: the build has no fn main to run; the entry runs the test_ functions of the _test files */
extern int test_build;
extern const char **build_flags;   /* --flag names, for build::flag */
extern u32 n_build_flags;
extern VecU32 build_flags_asked;
int build_flag_call(u32 n);   /* a checked build::flag("name") call: 1 when --flag name was given */   /* the names build::flag calls ask for, StrIds: a --flag none asks for is a warning */
extern VecU32 test_decls;

/* ---- declarations ---- */
enum { D_FN, D_EXTERN, D_TYPE, D_STATIC, D_IMPORT, D_LOCAL, D_PARAM, D_BLOCKPARAM };
enum {
	DF_PUB = 1, DF_MUT = 2, DF_RO = 4, DF_INLINE = 8, DF_BORROW = 16, DF_OWNPARAM = 32,
	DF_CHECKED = 64, DF_BUSY = 128, DF_GENERIC = 256, DF_INSTANCE = 512,
	DF_STACKPTR = 1024,   /* local: may hold the address of a local's stack memory */
	DF_STACKVIEW = 4096,  /* local: may hold a view of stack bytes (a slice of a local fixed array), in any type */
	DF_BUILTIN = 2048,    /* fn: #builtin, no body; aux2 is the builtin id the compiler runs for it */
	DF_FRESH = 8192,      /* local: may hold memory this function allocated in the current arena */
	DF_FOREIGN = 16384,   /* local: may hold memory from elsewhere, a buffer whose arena this function cannot see */
	DF_ALIASED = 32768,   /* local: a *mut to it (or into it) was kept, so writes through pointers may reach it */
};
typedef struct {
	u8 kind; u16 flags; u16 mod;
	StrId name;
	u32 node;
	TypeId type;
	u32 aux;    /* fn/extern: sig; import: module; local: path root */
	u32 aux2;   /* local: arena depth of the binding itself */
	u32 vdepth; /* local: arena depth the bound value belongs to, <= aux2 */
	u32 tok;
} Decl;
typedef VEC(Decl) VecDecl;
extern VecDecl decls;

#define BIL_PENDING 0x80000000u   /* Sig.block_in_loop not yet found from the body */
typedef struct { StrId name; TypeId type; u8 own; u32 def; u32 tok; u32 decl; } SigParam;
typedef struct {
	u32 pstart, np;
	TypeId ret;
	u32 node, decl;
	u32 local_first, local_end;   /* decl range of params and locals, for inline expansion */
	u8 is_inline, is_extern, is_unsafe;
	StrId link;
	u32 block_in_loop;            /* bit i: #block param i is called inside a loop of the body; BIL_PENDING: not yet looked */
} Sig;
typedef VEC(SigParam) VecSigParam;
typedef VEC(Sig) VecSig;
extern VecSigParam sparams;
extern VecSig sigs;

/* ---- builtins ---- */
enum {
	BI_NONE,
	BI_PUSH, BI_POP, BI_LEN, BI_CAP, BI_CLEAR, BI_AT, BI_AT_MUT, BI_GET, BI_SWAP_REMOVE, BI_SLICE,
	BI_LAST, BI_FREE, BI_DRAIN, BI_RESIZE, BI_INSERT_AT, BI_REMOVE_AT,
	BI_PUT, BI_HAS, BI_REMOVE, BI_GET_PTR,
	BI_EQ, BI_STARTS_WITH, BI_ENDS_WITH, BI_FIND, BI_PUSH_STR, BI_AS_STR, BI_WRITE, BI_PARSE_INT, BI_PARSE_FLOAT,
	BI_TRIM, BI_STR_AS_BYTES,
	BI_PRINT, BI_PRINTLN, BI_EPRINTLN, BI_FMT, BI_PANIC, BI_ASSERT, BI_CLONE, BI_FORGET,
	BI_SOME, BI_NONE_V, BI_OK, BI_ERR, BI_REPLACE, BI_TAKE, BI_MOVE_OUT,
	BI_MIN, BI_MAX, BI_ABS, BI_CLAMP,
	BI_SQRT, BI_SIN, BI_COS, BI_TAN, BI_ATAN2, BI_FLOOR, BI_CEIL, BI_ROUND, BI_POW, BI_EXP, BI_LOG,
	BI_ASIN, BI_ACOS, BI_ATAN, BI_LOG2, BI_HYPOT, BI_FMOD, BI_SORT, BI_SORT_BY,
	BI_WRAPPING_ADD, BI_WRAPPING_SUB, BI_WRAPPING_MUL, BI_POPCOUNT, BI_CTZ, BI_CLZ,
	/* iteration */
	BI_EACH, BI_EACH_INDEXED, BI_RANGE, BI_SPLIT,
	/* reached only through a #builtin fn declaration in std: never a name in source */
	BI_WITH_CAP, BI_WITH_LEN, BI_PTR, BI_FROM_PTR, BI_AS_BYTES, BI_AS_BYTES_MUT, BI_SIZE,
	/* std/pool.pmr */
	BI_POOL_MAKE, BI_POOL_INSERT, BI_POOL_REMOVE, BI_POOL_HAS, BI_POOL_LEN, BI_POOL_CAP, BI_POOL_CLEAR, BI_POOL_SLOT,
	BI_POOL_EQ, BI_POOL_INDEX, BI_POOL_INDEX_MUT, BI_POOL_EACH, BI_POOL_EACH_MUT, BI_POOL_FREE,
	/* the mem:: namespace (move_out is above): names are "mem::at" and so on, never identifiers */
	BI_MEM_AT, BI_MEM_ALLOC, BI_MEM_ALLOC_ZEROED, BI_MEM_WRITE, BI_MEM_COPY, BI_MEM_IS_NULL,
	BI_MEM_USED, BI_MEM_PEAK, BI_MEM_ALLOCS, BI_MEM_DEPTH, BI_MEM_DEPTH_OF,   /* the arena counters: safe reads */
	/* std/web.pmr */
	BI_WEB_RUN,
	/* std/thread.pmr */
	BI_THREAD_SPAWN, BI_THREAD_JOIN, BI_CHAN_MAKE, BI_CHAN_SEND, BI_CHAN_RECV, BI_CHAN_TRY_RECV, BI_CHAN_CLOSE, BI_CHAN_LEN, BI_CHAN_EACH,
	BI_BUILD_FLAG,   /* build::flag("name"): a constant */
	BI_COUNT
};
extern const char *bi_names[];

/* ---- side tables, one entry per node ---- */
enum {
	C_ADDR = 1,       /* pass the address of this place (implicit &) */
	C_NARROW = 2,     /* a narrowed view: aux = payload offset */
	C_NARROW_PTR = 4, /* the narrowed thing is a pointer: add the offset to its value */
	C_BUILTIN = 8,    /* node_ref is a builtin id */
	C_AUTODEREF = 16, /* field access through a pointer */
	C_ARENA_DEPTH = 32,
	C_INLINE = 64,    /* call of an inline function */
	C_BLOCKCALL = 128,/* call of a #block parameter */
	C_DOTREF = 256,   /* dot-call receiver taken by address */
	C_RO = 512,       /* a read-only value */
	C_TEMP = 1024,    /* an implicit address of a temporary */
	C_UNSAFE = 2048,
	/* 4096 is the checker's "already checked" mark */
	C_USERIDX = 8192, /* a deref the checker made from x[i] on a user type: *index(x, i) */
	C_FNADDR = 1 << 21, /* an identifier naming a function, used as a value: its address */
	C_FNCALL = 1 << 22, /* a call through a *fn value: the callee is NA(n), aux = the argument record */
	C_FOLD = 1 << 20, /* an untyped constant expression folded to one value: aux = index into nums */
	C_IF_THEN = 1 << 23, /* an if on a build constant (std/build) that is true: only the then-arm is made */
	C_IF_ELSE = 1 << 24, /* ... that is false: only the else-arm */
	C_DIRECT = 1 << 26, /* compiler-generated call: node_ref already identifies its declaration */
	C_CAPTURE = 1 << 25, /* a part of an assert's condition: gen keeps its value for the failure message */
};
extern u32 *node_type;    /* type of the expression */
extern u32 *node_ref;     /* resolved decl, or builtin id */
extern u32 *node_conv;    /* convert the value to this type, or NONE */
extern u32 *node_cfl;     /* C_* flags */
extern u32 *node_aux;     /* misc per node */
void sema_tables_grow(void);

/* the program */
extern u32 main_decl;
extern u32 main_err_op;   /* fn main() -> Nothing or E: how the entry prints E (a fmt_decl_for op), else NONE */
extern int check_need_main;   /* the main module must have fn main: not for the library */
extern u32 prelude_mod;      /* the module of std/str.pmr, loaded into every program */
extern u32 prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod;   /* std/array.pmr, map.pmr, string.pmr and core.pmr, loaded the same way */
extern VecU32 fn_order;      /* fn decls to generate */
extern u32 pr_writer_type;   /* std/string's Writer: the type a print call builds its text through */
/* in a print record, instead of an op_fmt decl: the enum tag's name is printed, or a builtin type's text is made inline */
#define PR_NAME 0x80000000u
#define PR_BI 0x40000000u
enum { PR_STR = 1, PR_BOOL, PR_INT, PR_U64, PR_F64, PR_F32, PR_HEX, PR_QSTR, PR_FN, PR_HANDLE, PR_OPAQUE };
/* PR_DEF | k: the k-th type of deffmt_types, printed by a function gen writes for it (pf<type>): a struct,
   an enum with payloads, ?T, T or E, an Array, a Slice, a [N]T or a Map without an op_fmt of its own */
#define PR_DEF 0x20000000u
extern VecU32 sort_cmps;   /* pairs: a sort call node, the element type's op_cmp it orders by */
extern VecU32 deffmt_types, deffmt_first, deffmt_ops;   /* per k: the type, and where its parts' ops start in deffmt_ops */
extern u8 *deffmt_live;   /* per k, after prune_fns: a reached print uses it, so gen writes it */
/* how many parts a default-printed type has: fields, variants, ok and err, key and value, or the one inside */
static inline u32 deffmt_nparts(TypeId t) {
	int k = types.v[t].kind;
	return k == TY_STRUCT || k == TY_UNION ? types.v[t].count : k == TY_RESULT || k == TY_MAP ? 2 : 1;
}
void prune_fns(void);        /* drops the fns main and the tests never reach from fn_order */
extern VecU32 static_order;
extern u8 *static_dead;       /* per decl, after prune_fns: a std global nothing live reads, not emitted */
extern u8 *static_guard;      /* per decl, after prune_fns: a function an earlier initializer reaches reads this global, so a debug build checks its reads */
extern u8 *fn_noinline;       /* per decl, after prune_fns: the C compiler must not inline it, see stack_locals_in */
extern VecU32 module_init_order;  /* static decls in init order */
extern VecU32 spawn_types;   /* the *fn types thread::spawn is called with: gen writes a thread entry per type */
void check_program(void);
int ffi_holds_ptr(TypeId t);   /* a type that crosses to C holds a pointer somewhere */
u32 builtin_decl_of_call(u32 call);   /* the std declaration a call of a builtin stands for, or NONE: for documentation and jump to definition */
int module_lookup(u32 mod, StrId name);   /* decl or -1 */

#endif
