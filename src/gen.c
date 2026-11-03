/* The code generator: one walk per function over the checked AST, emitting tinygen calls.
 * Scalars are tinygen values; everything else lives in memory and is passed around as an
 * address. Inline functions (with #block parameters) are expanded at every call. */
#include "sema.h"
#include "tinygen.h"
#include <math.h>

static __thread tyg_module *M;
int gen_release;               /* --release: no arena depth check, no poisoning */
int gen_unchecked;             /* --unchecked: + - * wrap and u8(x) truncates */
int gen_arch = -1, gen_os = -1, gen_dwarf;  /* --target: a tyg_arch and tyg_os, -1 for the host; DWARF debug info on Windows */
static __thread tyg_proc *P;
static __thread tyg_file *mod_file;
static __thread int gen_c;     /* this worker writes C */

/* The locals of the function being generated: size, and bit 31 once its address is taken.
   A C build hands rt_arena_push the end of the highest such local, see frame_top. */
static __thread VecU32 loc_info;
static tyg_local local_new(tyg_proc *p, int64_t size, int64_t align) {
	tyg_local l = (tyg_local_new)(p, size, align);
	while (loc_info.n <= (u32)l) vpush(loc_info, 0);
	loc_info.v[l] = (u32)size;
	return l;
}
static tyg_val addr_of(tyg_proc *p, tyg_addr a) {
	if (a.kind == TYG_ADDR_LOCAL && (u32)a.base < loc_info.n) loc_info.v[a.base] |= 1u << 31;
	return (tyg_addr_of)(p, a);
}
#define tyg_local_new local_new
#define tyg_addr_of addr_of

/* ---- storage of declarations ---- */
enum { ST_NONE, ST_LOCAL, ST_VAL, ST_SYM };
typedef struct { u8 kind; i32 base; } Store;
static __thread Store *dstore;      /* per decl */
static __thread tyg_sym *dsym;      /* per decl: functions, statics, externs */
static __thread tyg_sym *thsym;     /* per spawn_types entry: the thread entry for that *fn type */
static __thread tyg_sym *dfsym;     /* per deffmt_types entry: its printer pf<type>(x: *T, w: *mut Writer) */
static __thread tyg_sig *dfsig;
/* a thread's record (rt/rt.c's RtThread): the runtime's 64 bytes, the argument, then the result */
#define THR_FN 64    /* the record: the runtime's 64 bytes, the *fn, the argument at THR_ARG, the result at thr_roff */
#define THR_ARG 80
static u32 tsize(TypeId t);
static u32 thr_roff(TypeId arg) { return THR_ARG + ((tsize(arg) + 15) & ~15u); }
static u32 spawn_index(TypeId ft) {   /* the thread entry of a *fn type: its index in spawn_types */
	u32 k; for (k = 0; k < spawn_types.n && spawn_types.v[k] != ft; k++) {}
	return k;
}
static __thread tyg_sig **sigcache; /* per sig */
static __thread u32 dcap;

typedef struct { u32 body; u32 drec; u32 np; u32 frame; TypeId bt; } BlockBind;
static __thread VEC(BlockBind) binds;
static __thread u32 *dbind;         /* per decl: block binding index */
static u8 *static_data;              /* per decl, worker 0: 1 when a static is constant data, not set by pmr_entry */
static int guards_n;                 /* how many globals prune_fns found a debug build must guard */
static __thread tyg_sym *rsym;       /* per guarded global: the byte that says its initializer ran; only with guards_n */

static tyg_addr store_addr(Store s) {
	switch (s.kind) {
	case ST_LOCAL: return tyg_at_local(s.base, 0);
	case ST_VAL: return tyg_at_val((tyg_val)s.base, 0);
	case ST_SYM: return tyg_at_sym(s.base, 0);
	}
	fprintf(stderr, "internal: declaration without storage\n");
	abort();
}

/* ---- frames and loops ---- */
typedef struct { int is_inline; tyg_block exit; tyg_addr result; int has_result; TypeId ret; u32 arena; } Frame;
static __thread VEC(Frame) frames;
static __thread u32 cur_frame;
/* the arena blocks and in(...) redirects open here, innermost last: a return or break undoes them in order */
static __thread u32 cur_arena;
#define MAX_SCOPES 1024
static __thread u8 scope_in[MAX_SCOPES];           /* 1: an in(...), 0: an arena block */
static __thread tyg_local scope_old[MAX_SCOPES];   /* an in(...)'s saved allocation target */
static void scope_push(int in, tyg_local old) {
	if (cur_arena >= MAX_SCOPES) { fprintf(stderr, "internal: arena blocks and in(...) nested too deep\n"); abort(); }
	scope_in[cur_arena] = (u8)in; scope_old[cur_arena] = old; cur_arena++;
}
enum { GL_LOOP, GL_BLOCKRUN };
typedef struct { int kind; StrId label; u32 frame; tyg_block brk, cont; u32 arena; int inline_for; } GLoop;
static __thread VEC(GLoop) gloops;
static __thread u32 here_tok = NONE;

/* ---- types ---- */
static tyg_scalar sc(TypeId t) {
	switch (types.v[t].kind) {
	case TY_BOOL: case TY_I8: case TY_U8: return TYG_I8;
	case TY_I16: case TY_U16: return TYG_I16;
	case TY_I32: case TY_U32: return TYG_I32;
	case TY_I64: case TY_U64: case TY_PTR: case TY_MAP: case TY_HANDLE: case TY_THREAD: case TY_CHANNEL: case TY_FNPTR: return TYG_I64;
	case TY_F32: return TYG_F32;
	case TY_F64: return TYG_F64;
	}
	return TYG_VOID;
}
static int is_scalar(TypeId t) { return type_is_scalar(t); }
static u32 tsize(TypeId t) { type_layout(t, NONE); return types.v[t].size; }
static u32 talign(TypeId t) { type_layout(t, NONE); return types.v[t].align ? types.v[t].align : 1; }

static __thread const tyg_type **tgc;   /* per type: its tinygen type in this thread's module */
static const tyg_type *tgrecord(TypeId t);

/* the tinygen type of a value: scalars as themselves, everything else as a record */
static const tyg_type *tgtype(TypeId t) {
	Type *ty = &types.v[t];
	if (tgc[t]) return tgc[t];
	const tyg_type *r;
	switch (ty->kind) {
	case TY_BOOL: case TY_U8: r = tyg_type_int(M, TYG_I8, 0); break;
	case TY_I8: r = tyg_type_int(M, TYG_I8, 1); break;
	case TY_I16: r = tyg_type_int(M, TYG_I16, 1); break;
	case TY_U16: r = tyg_type_int(M, TYG_I16, 0); break;
	case TY_I32: r = tyg_type_int(M, TYG_I32, 1); break;
	case TY_U32: r = tyg_type_int(M, TYG_I32, 0); break;
	case TY_I64: r = tyg_type_int(M, TYG_I64, 1); break;
	case TY_U64: r = tyg_type_int(M, TYG_I64, 0); break;
	case TY_F32: r = tyg_type_scalar(M, TYG_F32); break;
	case TY_F64: r = tyg_type_scalar(M, TYG_F64); break;
	case TY_PTR: case TY_MAP: case TY_THREAD: case TY_CHANNEL: case TY_FNPTR: r = tyg_type_ptr(M); break;
	case TY_HANDLE: r = tyg_type_int(M, TYG_I64, 0); break;
	case TY_NOTHING: case TY_NEVER: r = tyg_type_scalar(M, TYG_VOID); break;
	default: r = tgrecord(t); break;
	}
	tgc[t] = r;
	return r;
}

/* inside a record a pointer is an 8-byte integer: every layout reserves 8 bytes for
   it, also on wasm32, where a C pointer has 4 */
static const tyg_type *tgfield(TypeId t) {
	int k = types.v[t].kind;
	if (k == TY_PTR || k == TY_MAP || k == TY_THREAD || k == TY_CHANNEL || k == TY_FNPTR) return tyg_type_scalar(M, TYG_I64);
	return tgtype(t);
}

static const tyg_type *tgrecord(TypeId t) {
	type_layout(t, NONE);
	Type *ty = &types.v[t];
	tyg_field fsmall[64], *f = fsmall; int n = 0;
	if (ty->count + 4 > 64) f = xrealloc(NULL, (ty->count + 4) * sizeof *f);   /* a record, whatever its field count */
	const tyg_type *i64t = tyg_type_scalar(M, TYG_I64), *i32t = tyg_type_scalar(M, TYG_I32);
	switch (ty->kind) {
	case TY_STR: case TY_SLICE: f[n].type = i64t; f[n++].offset = 0; f[n].type = i64t; f[n++].offset = 8; break;
	case TY_STRING: case TY_ARRAY: f[n].type = i64t; f[n++].offset = 0; f[n].type = i64t; f[n++].offset = 8; f[n].type = i64t; f[n++].offset = 16; break;
	case TY_POOL: for (int k = 0; k < 7; k++) { f[n].type = i64t; f[n++].offset = k * 8; } break;   /* rt.c's RtPool */
	case TY_FIXED:
		/* a record around the array, so it can be passed and returned by value in C too */
		if (tsize(ty->a)) { f[n].type = tyg_type_array(M, tgfield(ty->a), ty->b); f[n++].offset = 0; }
		break;
	case TY_STRUCT:
		for (u32 i = 0; i < ty->count; i++) {
			TField fl = tfields.v[types.v[t].fields + i];
			if (!tsize(fl.type)) continue;
			f[n].type = tgfield(fl.type); f[n++].offset = fl.offset;
		}
		break;
	case TY_OPT: f[n].type = i32t; f[n++].offset = 0; if (tsize(ty->a)) { f[n].type = tgfield(ty->a); f[n++].offset = ty->payload_off; } break;
	case TY_RESULT:
		f[n].type = i32t; f[n++].offset = 0;
		if (tsize(ty->a)) { f[n].type = tgfield(ty->a); f[n++].offset = ty->payload_off; }
		if (tsize(ty->b)) { f[n].type = tgfield(ty->b); f[n++].offset = ty->payload_off; }
		break;
	case TY_UNION: case TY_ERRSET:
		f[n].type = i32t; f[n++].offset = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TypeId vt = tfields.v[types.v[t].fields + i].type;
			if (!tsize(vt)) continue;
			f[n].type = tgfield(vt); f[n++].offset = ty->payload_off;
		}
		break;
	}
	ty = &types.v[t];
	const tyg_type *rec = tyg_type_record(M, ty->size ? ty->size : 1, ty->align ? ty->align : 1, f, n);
	if (f != fsmall) free(f);
	return rec;
}

static tyg_sig *sig_of(u32 s) {
	if (sigcache[s]) return sigcache[s];
	Sig *sg = &sigs.v[s];
	const tyg_type *ps[64]; int n = 0;
	for (u32 i = 0; i < sg->np; i++) {
		TypeId pt = sparams.v[sg->pstart + i].type;
		if (types.v[pt].kind == TY_BLOCK) continue;
		ps[n++] = tgtype(pt);
	}
	unsigned fl = sg->ret == T_NEVER_ID ? TYG_SIG_NORETURN : 0;
	sigcache[s] = tyg_sig_new(M, tgtype(sg->ret), ps, n, fl);
	return sigcache[s];
}

/* ---- small helpers ---- */
typedef struct { tyg_val v; tyg_addr a; int mem; int dead; } GV;

static tyg_val ic(i64 v) { return tyg_iconst(P, TYG_I64, v); }
static tyg_addr addr_off(tyg_addr a, i64 off) { a.offset += off; return a; }
static tyg_addr temp(TypeId t) { u32 s = tsize(t); return tyg_at_local(tyg_local_new(P, s ? s : 1, talign(t)), 0); }
static GV gv_val(tyg_val v) { GV g; memset(&g, 0, sizeof g); g.v = v; return g; }
static GV gv_mem(tyg_addr a) { GV g; memset(&g, 0, sizeof g); g.a = a; g.mem = 1; return g; }

static GV load(tyg_addr a, TypeId t) {
	if (is_scalar(t)) return gv_val(tyg_load(P, sc(t), a, 0));
	return gv_mem(a);
}
static void store(tyg_addr dst, GV g, TypeId t) {
	if (g.dead) return;  /* the value of code that never finished */
	if (is_scalar(t)) { tyg_store(P, sc(t), dst, g.v, 0); return; }
	u32 s = tsize(t);
	if (s) tyg_move(P, dst, g.a, s);
}
static tyg_addr to_mem(GV g, TypeId t) {
	if (g.mem) return g.a;
	tyg_addr a = temp(t);
	tyg_store(P, sc(t), a, g.v, 0);
	return a;
}
static GV dummy(TypeId t) {
	/* after a Never call the block is terminated: continue in a dead block */
	if (tyg_block_terminated(P)) tyg_block_set(P, tyg_block_new(P));
	GV g;
	if (is_scalar(t)) { tyg_scalar s = sc(t); g = gv_val(s == TYG_F32 || s == TYG_F64 ? tyg_fconst(P, s, 0) : tyg_iconst(P, s, 0)); }
	else g = gv_mem(temp(t));
	g.dead = 1;
	return g;
}
static int terminated(void) { return tyg_block_terminated(P); }

/* ---- runtime calls ---- */
typedef struct { const char *name; tyg_sym sym; } RtFn;
static __thread RtFn rtfns[128]; static __thread int nrt;
static tyg_sym rt_sym(const char *name) {
	for (int i = 0; i < nrt; i++) if (!strcmp(rtfns[i].name, name)) return rtfns[i].sym;
	rtfns[nrt].name = name;
	rtfns[nrt].sym = tyg_symbol(M, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	return rtfns[nrt++].sym;
}
/* argument kinds: 'l' i64, 'p' pointer, 'd' f64, 'f' f32 */
static tyg_val rtcall(const char *name, char ret, const char *kinds, ...) {
	const tyg_type *ps[16]; tyg_arg args[16];
	int n = (int)strlen(kinds);
	va_list ap; va_start(ap, kinds);
	for (int i = 0; i < n; i++) {
		tyg_val v = va_arg(ap, tyg_val);
		memset(&args[i], 0, sizeof args[i]);
		args[i].val = v;
		ps[i] = kinds[i] == 'd' ? tyg_type_scalar(M, TYG_F64) : kinds[i] == 'f' ? tyg_type_scalar(M, TYG_F32) : kinds[i] == 'p' ? tyg_type_ptr(M) : tyg_type_scalar(M, TYG_I64);
	}
	va_end(ap);
	const tyg_type *rt = ret == 'v' ? tyg_type_scalar(M, TYG_VOID) : ret == 'd' ? tyg_type_scalar(M, TYG_F64) : ret == 'f' ? tyg_type_scalar(M, TYG_F32) : ret == 'p' ? tyg_type_ptr(M) : tyg_type_scalar(M, TYG_I64);
	tyg_sig *s = tyg_sig_new(M, rt, ps, n, ret == 'n' ? TYG_SIG_NORETURN : 0);
	if (ret == 'n') s = tyg_sig_new(M, tyg_type_scalar(M, TYG_VOID), ps, n, TYG_SIG_NORETURN);
	return tyg_call(P, s, tyg_direct(rt_sym(name)), args, n, NULL, NULL);
}

/* rt_arena_push(top): an address above every local of this frame and below its callers' locals,
   so the runtime can tell which locals may be declared inside the block (rt.c stack_depth).
   tinygen keeps every local below the frame pointer. A C compiler need not, so a C build uses
   the end of the highest local whose address is taken, worked out in fn_pre at entry. */
static __thread tyg_local fn_top = -1;
static __thread tyg_block fn_pre, fn_body;
static tyg_val frame_top(void) {
	if (gen_release) return ic(0);   /* no depth check */
	if (!gen_c) return tyg_intrin(P, TYG_FRAME_ADDRESS, 0);
	if (fn_top < 0) return ic(-1);   /* not in gen_fn: any local above the block may be the opener's */
	return tyg_load(P, TYG_I64, tyg_at_local(fn_top, 0), 0);
}
static void frame_top_begin(void) {
	if (gen_release || !gen_c) return;
	fn_top = tyg_local_new(P, 8, 8);
	fn_pre = tyg_block_new(P); fn_body = tyg_block_new(P);
	tyg_jump(P, fn_pre);
	tyg_block_set(P, fn_body);
}
static void frame_top_end(void) {
	if (fn_top < 0) return;
	tyg_block_set(P, fn_pre);
	tyg_val top = ic(0);
	for (u32 l = 0; l < loc_info.n; l++) {
		if (!(loc_info.v[l] >> 31)) continue;
		tyg_val e = tyg_bin(P, TYG_ADD, (tyg_addr_of)(P, tyg_at_local((tyg_local)l, 0)), ic(loc_info.v[l] & 0x7fffffff));
		top = tyg_select(P, tyg_cmp(P, TYG_ULT, top, e), e, top);
	}
	tyg_store(P, TYG_I64, tyg_at_local(fn_top, 0), top, 0);
	tyg_jump(P, fn_body);
	fn_top = -1;
}

/* ---- the call chain a panic prints (see rt/rt.c) ----
 * Native: no code at all. The runtime walks the frame pointers at panic time and reads the
 * object's symbols and line table; gen only hands it a table from symbol to source file and
 * name (gen_trace). wasm has no stack to walk, so there (gen_shadow) every function pushes
 * {id, line} at entry and pops at each return; before a call the caller stores its line into
 * its own frame slot. The slot's address (me) is computed once at entry, so a call costs one
 * store, an entry a load, an add, a compare, two stores, a return one store. Inline functions
 * run in the caller's frame; one from another module stores its call line too, so a panic in
 * its body can name the frame it runs in. */
int gen_trace;                       /* build with stack traces */
int gen_shadow;                      /* ... and keep them in a shadow stack: wasm only */
int gen_trace_slots = 65536;         /* rt.c's SS_MAX on wasm */
static u32 *fn_tid;                  /* per decl: function id + 1, 0 for none */
static u32 trace_nfn;
static u8 *trace_blob; static u32 trace_blob_len;
static __thread tyg_sym ss_syms[1] = {TYG_NO_SYM};
static __thread tyg_val trace_me;    /* the current function's frame slot; 0 outside a function */
static __thread int trace_in_fn;
static __thread u32 trace_mod;       /* the file of the function being generated */
static __thread int inline_depth;
static tyg_sym ss_sym(int i) {
	if (ss_syms[i] == TYG_NO_SYM) ss_syms[i] = tyg_symbol(M, "rt_ss_top", TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	return ss_syms[i];
}
static void trace_enter(u32 d);
static void trace_pop(void);
static void trace_line(u32 tok);

/* string literals, NUL terminated so they double as C strings */
static __thread tyg_sym *strsyms; static __thread u32 strsyms_cap;
static tyg_sym str_sym(StrId s) {
	if (s >= strsyms_cap) {
		u32 nc = s + 1024;
		strsyms = xrealloc(strsyms, nc * sizeof *strsyms);
		for (u32 i = strsyms_cap; i < nc; i++) strsyms[i] = TYG_NO_SYM;
		strsyms_cap = nc;
	}
	if (strsyms[s] != TYG_NO_SYM) return strsyms[s];
	char name[32]; snprintf(name, sizeof name, ".Lstr%u", s);
	tyg_sym sym = tyg_symbol(M, name, 0);
	/* tinygen keeps the pointer until the module is written, and the interner may move its
	   bytes when it grows: hand it a copy that stays put */
	char *bytes = xrealloc(NULL, str_len(s) + 1);
	memcpy(bytes, str_of(s), str_len(s) + 1);
	tyg_data(M, sym, TYG_SECTION_RODATA, bytes, str_len(s) + 1, 1);
	strsyms[s] = sym;
	return sym;
}
static tyg_val str_ptr(StrId s) { return tyg_addr_of(P, tyg_at_sym(str_sym(s), 0)); }
static tyg_val cstr(const char *s) { return str_ptr(intern_c(s)); }

static StrId file_str(u32 tok) { return intern_c(mods.v[toks.v[tok].mod].path); }
static i64 line_of(u32 tok) { u32 l, c; tok_pos(tok, &l, &c); return l; }

static void panic_at(u32 tok, const char *msg) {
	rtcall("rt_panic", 'n', "plpl", cstr(msg), ic((i64)strlen(msg)), str_ptr(file_str(tok)), ic(line_of(tok)));
	tyg_unreachable(P);
}
/* if !ok, panic */
static void check_or_panic(tyg_val ok, u32 tok, const char *msg) {
	tyg_block good = tyg_block_new(P), bad = tyg_block_new(P);
	tyg_branch(P, ok, good, bad);
	tyg_block_set(P, bad);
	panic_at(tok, msg);
	tyg_block_set(P, good);
}
static void bounds(tyg_val i, tyg_val len, u32 tok) {
	tyg_block good = tyg_block_new(P), bad = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_ULT, i, len), good, bad);
	tyg_block_set(P, bad);
	rtcall("rt_panic_bounds", 'n', "llpl", i, len, str_ptr(file_str(tok)), ic(line_of(tok)));
	tyg_unreachable(P);
	tyg_block_set(P, good);
}

static void trace_enter(u32 d) {
	if (!gen_shadow || !fn_tid[d]) return;
	tyg_val top = tyg_load(P, TYG_I64, tyg_at_sym(ss_sym(0), 0), 0);
	tyg_val me = tyg_bin(P, TYG_ADD, top, ic(8));
	/* rt.c's array is gen_trace_slots * 8 bytes, aligned to its size: stepping past its end clears the low bits */
	tyg_val wrapped = tyg_bin(P, TYG_AND, me, ic((i64)gen_trace_slots * 8 - 1));
	tyg_block good = tyg_block_new(P), bad = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, wrapped, ic(0)), bad, good);
	tyg_block_set(P, bad);
	rtcall("rt_ss_overflow", 'n', "l", ic(fn_tid[d] - 1));
	tyg_unreachable(P);
	tyg_block_set(P, good);
	tyg_store(P, TYG_I64, tyg_at_sym(ss_sym(0), 0), me, 0);
	tyg_store(P, TYG_I32, tyg_at_val(me, 0), tyg_iconst(P, TYG_I32, fn_tid[d] - 1), 0);
	trace_me = me; trace_in_fn = 1; trace_mod = toks.v[decls.v[d].tok].mod; inline_depth = 0;
}
/* before every return: the caller's frame is the top again */
static void trace_pop(void) {
	if (!trace_in_fn) return;
	tyg_store(P, TYG_I64, tyg_at_sym(ss_sym(0), 0), tyg_bin(P, TYG_SUB, trace_me, ic(8)), 0);
}
/* A function inlined from another module runs under that module's lines. Natively the line table
   must still say where the call sits, so a row of the call's own line goes first, and a store
   through a local's address (tinygen has no no-op, and drops a plain dead store) gives it an address. On wasm the caller's frame slot gets the line. */
static void anchor_call(u32 tok);
/* before a call: this frame's current line */
static void trace_line(u32 tok) {
	if (!trace_in_fn) return;
	tyg_store(P, TYG_I32, tyg_at_val(trace_me, 4), tyg_iconst(P, TYG_I32, line_of(tok)), 0);
}
static void anchor_call(u32 tok) {
	if (gen_shadow) { trace_line(tok); return; }
	if (!gen_trace) return;
	u32 line, col; tok_pos(tok, &line, &col);
	tyg_loc(P, mod_file[toks.v[tok].mod], (int)line, (int)col);
	/* through the local's address, or tinygen drops the store with the register-promoted local */
	tyg_val pa = tyg_addr_of(P, tyg_at_local(tyg_local_new(P, 1, 1), 0));
	tyg_store(P, TYG_I8, tyg_at_val(pa, 0), tyg_iconst(P, TYG_I8, 0), 0);
}

/* ---- debug builds: the arena depth check ----
 * A store of a value holding memory into a place in the arena image or a static must not
 * put an inner arena's memory into an outer place. The value's depth comes from its
 * pointers' addresses (rt_depth_check); the walk below visits every pointer in it. */
enum { DEST_NONE, DEST_STATIC, DEST_ADDR };

static void depth_walk(tyg_addr a, TypeId t, int dest_kind, tyg_val dest, u32 tok) {
	type_layout(t, NONE);
	if (!(types.v[t].flags & TF_HOLDS_MEM)) return;
	int k = types.v[t].kind;
	switch (k) {
	case TY_PTR: case TY_MAP: case TY_STR: case TY_STRING: case TY_ARRAY: case TY_SLICE: case TY_POOL: case TY_THREAD: case TY_CHANNEL: {
		/* a pointer, or a header whose first word is the buffer's address */
		tyg_val v = tyg_load(P, TYG_I64, a, 0);
		if (dest_kind == DEST_STATIC) rtcall("rt_depth_check_static", 'v', "ppl", v, str_ptr(file_str(tok)), ic(line_of(tok)));
		else rtcall("rt_depth_check", 'v', "pppl", v, dest, str_ptr(file_str(tok)), ic(line_of(tok)));
		return;
	}
	case TY_STRUCT:
		for (u32 i = 0; i < types.v[t].count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (tsize(f.type)) depth_walk(addr_off(a, f.offset), f.type, dest_kind, dest, tok);
		}
		return;
	case TY_FIXED: {
		/* every element, in a loop */
		TypeId et = types.v[t].a; u32 es = tsize(et);
		tyg_local il = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(il, 0), ic(0), 0);
		tyg_block head = tyg_block_new(P), body = tyg_block_new(P), done = tyg_block_new(P);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(types.v[t].b)), body, done);
		tyg_block_set(P, body);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
		depth_walk(tyg_at_val(tyg_bin(P, TYG_ADD, tyg_addr_of(P, a), tyg_bin(P, TYG_MUL, iv, ic(es))), 0), et, dest_kind, dest, tok);
		tyg_store(P, TYG_I64, tyg_at_local(il, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(1)), 0);
		tyg_jump(P, head);
		tyg_block_set(P, done);
		return;
	}
	case TY_OPT: case TY_RESULT: case TY_UNION: case TY_ERRSET: {
		/* the payload that the tag says is there */
		tyg_val tag = tyg_load(P, TYG_I32, a, 0);
		tyg_block done = tyg_block_new(P);
		u32 po = types.v[t].payload_off, cnt = k == TY_OPT ? 1 : k == TY_RESULT ? 2 : types.v[t].count;
		for (u32 i = 0; i < cnt; i++) {
			TypeId pt = k == TY_OPT ? types.v[t].a : k == TY_RESULT ? (i ? types.v[t].b : types.v[t].a) : tfields.v[types.v[t].fields + i].type;
			type_layout(pt, NONE);
			if (!tsize(pt) || !(types.v[pt].flags & TF_HOLDS_MEM)) continue;
			i64 tv = k == TY_OPT ? 1 : k == TY_ERRSET ? types.v[pt].tag : i;
			tyg_block yes = tyg_block_new(P), no = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, tv)), yes, no);
			tyg_block_set(P, yes);
			depth_walk(addr_off(a, po), pt, dest_kind, dest, tok);
			tyg_jump(P, done);
			tyg_block_set(P, no);
		}
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return;
	}
	}
}

/* check the value g of type t about to be stored; dest is an address inside the place */
static void depth_check(GV g, TypeId t, int dest_kind, tyg_val dest, u32 tok) {
	if (gen_release || dest_kind == DEST_NONE || g.dead) return;
	type_layout(t, NONE);
	if (!(types.v[t].flags & TF_HOLDS_MEM)) return;
	depth_walk(to_mem(g, t), t, dest_kind, dest, tok);
}

/* where a place lives: a plain local (the lexical escape rule covers it), a static, or
   anywhere behind a pointer or container, which the destination address tells */
static int place_dest(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (node_cfl[n] & C_NARROW_PTR) return DEST_ADDR;
		return d != NONE && decls.v[d].kind == D_STATIC ? DEST_STATIC : DEST_NONE;
	}
	case N_FIELDX:
		if (node_cfl[n] & (C_AUTODEREF | C_NARROW_PTR)) return DEST_ADDR;
		return place_dest(NA(n));
	case N_INDEX:
		/* an element of a [N]T lives where the array does */
		if (types.v[node_type[NA(n)]].kind == TY_FIXED && !(node_cfl[n] & C_AUTODEREF)) return place_dest(NA(n));
		return DEST_ADDR;
	case N_DEREF: return DEST_ADDR;
	case N_MARK: return place_dest(NA(n));
	}
	return DEST_NONE;
}

static GV gen_expr(u32 n);
static GV gen_value(u32 n);
static tyg_addr gen_place(u32 n);
static tyg_val hdr_field(tyg_val h, int off);
static u32 map_insert_place = NONE;   /* the m[k] of a set m[k] = v being generated: the slot is made */
static void gen_stmt(u32 n);
static void gen_block(u32 n);
static GV convert(GV g, TypeId from, TypeId to, u32 tok);

/* ---- conversions ---- */
/* every value of `from` fits `to` */
static int widen_fits(TypeId from, TypeId to) {
	if (type_is_float(from) || !type_is_int(from)) return 0;
	int sf = type_is_signed(from), st2 = type_is_signed(to);
	if (sf == st2) return type_bits(to) >= type_bits(from);
	if (!sf && st2) return type_bits(to) > type_bits(from);
	return 0;
}

static tyg_val num_convert(tyg_val v, TypeId from, TypeId to) {
	if (from == to) return v;
	tyg_scalar fs = sc(from), ts = sc(to);
	int fi = type_is_int(from) || types.v[from].kind == TY_BOOL || types.v[from].kind == TY_PTR;
	int ti = type_is_int(to) || types.v[to].kind == TY_BOOL || types.v[to].kind == TY_PTR;
	if (fi && ti) {
		int fb = type_bits(from), tb = type_bits(to);
		if (types.v[from].kind == TY_PTR) fb = 64;
		if (types.v[to].kind == TY_PTR) tb = 64;
		if (types.v[to].kind == TY_BOOL) return tyg_cmp(P, TYG_NE, v, tyg_iconst(P, fs, 0));
		if (fb == tb) return v;
		if (tb < fb) return tyg_convert(P, TYG_TRUNC, ts, v);
		return tyg_convert(P, type_is_signed(from) ? TYG_SEXT : TYG_ZEXT, ts, v);
	}
	if (fi && !ti) return tyg_convert(P, type_is_signed(from) ? TYG_SITOF : TYG_UITOF, ts, v);
	if (!fi && ti) return tyg_convert(P, type_is_signed(to) ? TYG_FTOSI : TYG_FTOUI, ts, v);
	if (fs == ts) return v;
	return tyg_convert(P, fs == TYG_F32 ? TYG_FEXT : TYG_FTRUNC, ts, v);
}

static void store_tag(tyg_addr a, i64 tag) { tyg_store(P, TYG_I32, a, tyg_iconst(P, TYG_I32, tag), 0); }

static GV convert(GV g, TypeId from, TypeId to, u32 tok) {
	if (from == to || to == NONE) return g;
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_NEVER || f->kind == TY_BAD) return dummy(to);
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) return gv_val(num_convert(g.v, from, to));
	if (f->kind == TY_PTR && t->kind == TY_PTR) return g;
	if ((f->flags & TF_VARIANT) && f->a == to) {
		type_layout(to, NONE);
		tyg_addr a = temp(to);
		tyg_zero(P, a, tsize(to));
		store_tag(a, f->b);
		if (tsize(from)) tyg_copy(P, addr_off(a, types.v[to].payload_off), g.a, tsize(from));
		return gv_mem(a);
	}
	if (t->kind == TY_ERRSET && (f->flags & TF_ERROR)) {
		type_layout(to, NONE);
		tyg_addr a = temp(to);
		tyg_zero(P, a, tsize(to));
		store_tag(a, f->tag);
		if (tsize(from)) tyg_copy(P, addr_off(a, types.v[to].payload_off), g.a, tsize(from));
		return gv_mem(a);
	}
	if (t->kind == TY_ERRSET && f->kind == TY_ERRSET) {
		tyg_addr a = temp(to);
		tyg_zero(P, a, tsize(to));
		tyg_copy(P, a, g.a, 4);
		u32 ps = f->size - f->payload_off;
		if (ps) tyg_copy(P, addr_off(a, t->payload_off), addr_off(g.a, f->payload_off), ps);
		return gv_mem(a);
	}
	if (t->kind == TY_OPT) {
		type_layout(to, NONE);
		tyg_addr a = temp(to);
		tyg_zero(P, a, tsize(to));
		if (f->kind == TY_NONE_LIT) return gv_mem(a);
		GV inner = convert(g, from, types.v[to].a, tok);
		store_tag(a, 1);
		store(addr_off(a, types.v[to].payload_off), inner, types.v[to].a);
		return gv_mem(a);
	}
	if (t->kind == TY_RESULT) {
		/* an error becomes err, anything else ok (the checker ruled out a T that is an error) */
		type_layout(to, NONE);
		int is_err = (f->flags & TF_ERROR) || f->kind == TY_ERRSET;
		TypeId pt = is_err ? t->b : t->a;
		GV inner = convert(g, from, pt, tok);
		tyg_addr a = temp(to);
		tyg_zero(P, a, tsize(to));
		store_tag(a, is_err ? 1 : 0);
		if (tsize(pt)) store(addr_off(a, types.v[to].payload_off), inner, pt);
		return gv_mem(a);
	}
	if ((f->kind == TY_STRING && t->kind == TY_STR) || (f->kind == TY_ARRAY && t->kind == TY_SLICE)) {
		/* the first two words are the same: a fresh header over the same buffer */
		tyg_addr a = temp(to);
		tyg_copy(P, a, g.a, 16);
		return gv_mem(a);
	}
	fprintf(stderr, "internal: no conversion from %s to %s\n", type_str(from), type_str(to));
	abort();
}

/* ---- places ---- */
static tyg_addr addr_of_expr(u32 n);

static u32 narrow_off(u32 n) { return node_aux[n] >> 20; }
static u32 field_off(u32 n) { return node_aux[n] & 0xFFFFFu; }
static GV narrow_value(u32 n, tyg_addr a) {
	/* a is the address of the original (an enum, or a pointer to one) */
	if (node_cfl[n] & C_NARROW_PTR) {
		tyg_val p = tyg_load(P, TYG_I64, a, 0);
		return gv_val(tyg_bin(P, TYG_ADD, p, ic(narrow_off(n))));
	}
	return load(addr_off(a, narrow_off(n)), node_type[n]);
}

/* a function called from an earlier initializer may reach this global before its own initializer
   ran: prune_fns found it, a debug build checks the byte its initializer sets */
static __attribute__((noinline, cold)) void guard_global(u32 n, u32 d) {
	char msg[256];
	snprintf(msg, sizeof msg, "global %s used before its initializer ran: move it above the global whose initializer reaches it", str_of(decls.v[d].name));
	check_or_panic(tyg_load(P, TYG_I8, tyg_at_sym(rsym[d], 0), 0), NT(n), msg);
}

static tyg_addr ident_addr(u32 n) {
	u32 d = node_ref[n];
	if (decls.v[d].kind == D_STATIC) {
		if (__builtin_expect(static_guard[d], 0)) guard_global(n, d);
		return tyg_at_sym(dsym[d], 0);
	}
	return store_addr(dstore[d]);
}

/* an assert's parts being kept (C_CAPTURE): their slots, and a flag each that says the part ran */
typedef struct { u32 n; const u32 *node; tyg_addr *slot; tyg_local *ran; } ACapGen;
static __thread ACapGen *acap_cur;
static __attribute__((cold, noinline)) void acap_keep(u32 n, GV g, const tyg_addr *place) {
	ACapGen *c = acap_cur;
	if (!c || terminated() || g.dead) return;
	for (u32 i = 0; i < c->n; i++) {
		if (c->node[i] != n) continue;
		TypeId t = node_type[n];
		if (place) { if (tsize(t)) tyg_copy(P, c->slot[i], *place, tsize(t)); }
		else store(c->slot[i], g, t);
		tyg_store(P, TYG_I8, tyg_at_local(c->ran[i], 0), tyg_iconst(P, TYG_I8, 1), 0);
		return;
	}
}

/* a part generated a second time, inside its own capture: kept once */
static __thread u32 acap_inside = NONE;
static __attribute__((cold, noinline)) tyg_addr gen_place_kept(u32 n) {
	u32 outer = acap_inside; acap_inside = n;
	tyg_addr a = gen_place(n);
	acap_inside = outer;
	GV g; memset(&g, 0, sizeof g);
	acap_keep(n, g, &a);
	return a;
}
static __attribute__((cold, noinline)) GV gen_expr_kept(u32 n) {
	u32 outer = acap_inside; acap_inside = n;
	GV g = gen_expr(n);
	acap_inside = outer;
	acap_keep(n, g, NULL);
	return g;
}

static tyg_addr index_place(u32 n);
static tyg_addr gen_place(u32 n) {
	if ((node_cfl[n] & C_CAPTURE) && n != acap_inside) return gen_place_kept(n);
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		tyg_addr a = ident_addr(n);
		if (node_cfl[n] & C_NARROW) {
			if (node_cfl[n] & C_NARROW_PTR) return tyg_at_val(narrow_value(n, a).v, 0);
			return addr_off(a, narrow_off(n));
		}
		return a;
	}
	case N_FIELDX: {
		tyg_addr a;
		if (node_cfl[n] & C_AUTODEREF) a = tyg_at_val(gen_value(NA(n)).v, 0);
		else a = addr_of_expr(NA(n));
		a = addr_off(a, field_off(n));
		if (node_cfl[n] & C_NARROW) {
			if (node_cfl[n] & C_NARROW_PTR) return tyg_at_val(narrow_value(n, a).v, 0);
			return addr_off(a, narrow_off(n));
		}
		return a;
	}
	case N_INDEX: {
		tyg_addr a = index_place(n);
		return (node_cfl[n] & C_NARROW) ? addr_off(a, narrow_off(n)) : a;
	}
	case N_DEREF: {
		tyg_addr a = tyg_at_val(gen_value(NA(n)).v, 0);
		return (node_cfl[n] & C_NARROW) ? addr_off(a, narrow_off(n)) : a;
	}
	case N_MARK: return gen_place(NA(n));
	}
	/* not a place: materialize */
	GV g = gen_value(n);
	return to_mem(g, node_conv[n] != NONE ? node_conv[n] : node_type[n]);
}

/* the element x[i] names; its size comes from the container, as a narrowed node has the variant's type */
static tyg_addr index_place(u32 n) {
	TypeId bt = node_type[NA(n)];
	tyg_addr h;
	if (types.v[bt].kind == TY_PTR) { h = tyg_at_val(gen_value(NA(n)).v, 0); bt = types.v[bt].a; }
	else h = addr_of_expr(NA(n));
	if (types.v[bt].kind == TY_MAP) {
		/* m[k]: the value's slot; set m[k] = v makes the slot, every other access needs the key */
		TypeId kt = types.v[bt].a, vt = types.v[bt].b;
		tyg_local ml = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(ml, 0), tyg_load(P, TYG_I64, h, 0), 0);
		tyg_addr k = to_mem(gen_value(NB(n)), kt);
		tyg_local sl = tyg_local_new(P, 8, 8);
		if (map_insert_place == n) {
			depth_check(gv_mem(k), kt, DEST_ADDR, tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), NT(n));
			tyg_local fresh = tyg_local_new(P, 8, 8);
			tyg_val slot = rtcall("rt_map_insert", 'l', "ppppl", tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), tyg_addr_of(P, k),
				tyg_addr_of(P, tyg_at_local(fresh, 0)), str_ptr(file_str(NT(n))), ic(line_of(NT(n))));
			tyg_store(P, TYG_I64, tyg_at_local(sl, 0), slot, 0);
			if (type_is_own(vt)) {
				/* an own value goes into a new entry only: the one there would be lost */
				tyg_block fine = tyg_block_new(P), dup = tyg_block_new(P);
				tyg_branch(P, tyg_cmp(P, TYG_EQ, tyg_load(P, TYG_I64, tyg_at_local(fresh, 0), 0), ic(1)), fine, dup);
				tyg_block_set(P, dup);
				rtcall("rt_panic_key_dup", 'n', "pl", str_ptr(file_str(NT(n))), ic(line_of(NT(n))));
				tyg_unreachable(P);
				tyg_block_set(P, fine);
			}
		} else {
			tyg_val slot = rtcall("rt_map_find", 'l', "pp", tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), tyg_addr_of(P, k));
			tyg_store(P, TYG_I64, tyg_at_local(sl, 0), slot, 0);
			tyg_block good = tyg_block_new(P), bad = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_SGE, slot, ic(0)), good, bad);
			tyg_block_set(P, bad);
			rtcall("rt_panic_key", 'n', "pl", str_ptr(file_str(NT(n))), ic(line_of(NT(n))));
			tyg_unreachable(P);
			tyg_block_set(P, good);
		}
		tyg_val m = tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0);
		tyg_val vp = tyg_bin(P, TYG_ADD, hdr_field(m, 8), tyg_bin(P, TYG_MUL, tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0), ic(tsize(vt))));
		return tyg_at_val(vp, 0);
	}
	if (types.v[bt].kind == TY_FIXED) {
		/* inline elements: the base address plus index * size, checked against the constant length */
		tyg_val idx = gen_value(NB(n)).v;
		if (sc(node_type[NB(n)]) != TYG_I64 && node_conv[NB(n)] == NONE) idx = num_convert(idx, node_type[NB(n)], T_INT_ID);
		bounds(idx, ic(types.v[bt].b), NT(n));
		u32 es = tsize(types.v[bt].a);
		return tyg_at_val(tyg_bin(P, TYG_ADD, tyg_addr_of(P, h), es == 1 ? idx : tyg_bin(P, TYG_MUL, idx, ic(es))), 0);
	}
	tyg_val idx = gen_value(NB(n)).v;
	if (sc(node_type[NB(n)]) != TYG_I64 && node_conv[NB(n)] == NONE) idx = num_convert(idx, node_type[NB(n)], T_INT_ID);
	tyg_val ptr = tyg_load(P, TYG_I64, h, 0);
	tyg_val len = tyg_load(P, TYG_I64, addr_off(h, 8), 0);
	bounds(idx, len, NT(n));
	u32 es = tsize(types.v[bt].a);
	tyg_val off = es == 1 ? idx : tyg_bin(P, TYG_MUL, idx, ic(es));
	return tyg_at_val(tyg_bin(P, TYG_ADD, ptr, off), 0);
}

static int gen_is_place(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: { u32 d = node_ref[n]; return d != NONE && !(node_cfl[n] & C_BUILTIN) && (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_PARAM || decls.v[d].kind == D_STATIC) && !(node_cfl[n] & C_NARROW_PTR); }
	case N_FIELDX: return !(node_cfl[n] & C_NARROW_PTR);
	case N_INDEX: case N_DEREF: return 1;
	case N_MARK: return gen_is_place(NA(n));
	}
	return 0;
}

/* the address of an aggregate-valued expression without converting it */
static tyg_addr addr_of_expr(u32 n) {
	if (gen_is_place(n)) return gen_place(n);
	GV g = gen_expr(n);
	return to_mem(g, node_type[n]);
}

/* ======================================================================
 * Expressions
 * ====================================================================== */

static TypeId vtype(u32 n) { return node_conv[n] != NONE ? node_conv[n] : node_type[n]; }

static GV gen_value(u32 n) {
	GV g = gen_expr(n);
	if (node_conv[n] != NONE && node_conv[n] != node_type[n] && NK(n) != N_MARK) g = convert(g, node_type[n], node_conv[n], NT(n));
	else if (NK(n) == N_MARK && node_conv[n] != NONE && node_conv[n] != node_type[n]) g = convert(g, node_type[n], node_conv[n], NT(n));
	return g;
}

/* an Array, [N]T, String or Str (or a pointer to one) given where *Slice(T) or *mut Slice(T) is wanted.
   Read-only, the header's first two words already are a Slice, so its address does. A writable slice
   (and a [N]T, which has no header) gets a header of its own, so writes to its len or ptr leave the source alone. */
static tyg_val gen_slice_arg(u32 a) {
	TypeId pt = node_conv[a], at = node_type[a];
	tyg_val h; TypeId src;
	if (node_cfl[a] & C_ADDR) {
		src = at;
		if ((node_cfl[a] & C_TEMP) || !gen_is_place(a)) h = tyg_addr_of(P, to_mem(gen_expr(a), at));
		else h = tyg_addr_of(P, gen_place(a));
	} else {
		src = types.v[at].a;
		h = gen_expr(a).v;
	}
	int fixed = types.v[src].kind == TY_FIXED;
	if (!types.v[pt].b && !fixed) return h;
	tyg_addr t = temp(types.v[pt].a);
	if (fixed) {
		tyg_store(P, TYG_I64, t, h, 0);
		tyg_store(P, TYG_I64, addr_off(t, 8), ic(types.v[src].b), 0);
	} else {
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		tyg_store(P, TYG_I64, t, tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0), 0), 0);
		tyg_store(P, TYG_I64, addr_off(t, 8), tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 8), 0), 0);
	}
	return tyg_addr_of(P, t);
}

/* a pointer argument: an implicit address, or a pointer value */
static tyg_val gen_ptr_arg(u32 a) {
	if (node_conv[a] != NONE && types.v[node_conv[a]].kind == TY_PTR && types.v[types.v[node_conv[a]].a].kind == TY_SLICE) return gen_slice_arg(a);
	if (node_cfl[a] & C_ADDR) {
		if ((node_cfl[a] & C_TEMP) || !gen_is_place(a)) {
			GV g = gen_expr(a);
			return tyg_addr_of(P, to_mem(g, node_type[a]));
		}
		return tyg_addr_of(P, gen_place(a));
	}
	return gen_value(a).v;
}

static GV gen_block_value(u32 b);
static GV gen_call(u32 n);
static tyg_val hdr_field(tyg_val h, int off) { return tyg_load(P, TYG_I64, tyg_at_val(h, off), 0); }
static GV gen_if(u32 n, int as_value);
static GV gen_ifas(u32 n, int as_value);
static GV gen_iflet(u32 n, int as_value);
static GV gen_match(u32 n, int as_value);
static GV gen_orelse(u32 n);

static tyg_cond cmp_cond(int op, TypeId t) {
	int f = type_is_float(t), s = type_is_signed(t) && !f;
	switch (op) {
	case T_EQEQ: return f ? TYG_FEQ : TYG_EQ;
	case T_NE: return f ? TYG_FNE : TYG_NE;
	case T_LT: return f ? TYG_FLT : s ? TYG_SLT : TYG_ULT;
	case T_LE: return f ? TYG_FLE : s ? TYG_SLE : TYG_ULE;
	case T_GT: return f ? TYG_FGT : s ? TYG_SGT : TYG_UGT;
	default: return f ? TYG_FGE : s ? TYG_SGE : TYG_UGE;
	}
}

static void panic_at(u32 tok, const char *msg);
static __thread u32 arith_tok = NONE;   /* the operator being generated, for division panics */

/* integer division and remainder: zero panics; MIN / -1 wraps instead of trapping */
static tyg_val int_divide(int op, tyg_val a, tyg_val b, TypeId t) {
	tyg_scalar s = sc(t);
	int sg = type_is_signed(t);
	tyg_block bad = tyg_block_new(P), ok = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, b, tyg_iconst(P, s, 0)), bad, ok);
	tyg_block_set(P, bad);
	panic_at(arith_tok, op == T_SLASH ? "division by zero" : "remainder by zero");
	tyg_block_set(P, ok);
	if (!sg) return tyg_bin(P, op == T_SLASH ? TYG_UDIV : TYG_UREM, a, b);
	tyg_local r = tyg_local_new(P, 8, 8);
	tyg_block neg1 = tyg_block_new(P), plain = tyg_block_new(P), done = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, b, tyg_iconst(P, s, -1)), neg1, plain);
	tyg_block_set(P, neg1);
	tyg_store(P, s, tyg_at_local(r, 0), op == T_SLASH ? tyg_un(P, TYG_NEG, a) : tyg_iconst(P, s, 0), 0);
	tyg_jump(P, done);
	tyg_block_set(P, plain);
	tyg_store(P, s, tyg_at_local(r, 0), tyg_bin(P, op == T_SLASH ? TYG_SDIV : TYG_SREM, a, b), 0);
	tyg_jump(P, done);
	tyg_block_set(P, done);
	return tyg_load(P, s, tyg_at_local(r, 0), 0);
}

/* + - * on integers panic on overflow, also in --release; --unchecked and the
   wrapping_ builtins wrap. Each check runs at the operand width. */
static __thread int wrapping_now;

static tyg_val checked(int op, tyg_val a, tyg_val b, TypeId t) {
	int sg = type_is_signed(t);
	tyg_ovfop o = op == T_PLUS ? (sg ? TYG_SADD_OVF : TYG_UADD_OVF) : op == T_MINUS ? (sg ? TYG_SSUB_OVF : TYG_USUB_OVF) : (sg ? TYG_SMUL_OVF : TYG_UMUL_OVF);
	tyg_val bad, r = tyg_bin_ovf(P, o, a, b, &bad);
	tyg_block over = tyg_block_new(P), fine = tyg_block_new(P);
	tyg_branch(P, bad, over, fine);
	tyg_block_set(P, over);
	panic_at(arith_tok, "integer overflow");
	tyg_block_set(P, fine);
	return r;
}

static tyg_val arith(int op, tyg_val a, tyg_val b, TypeId t) {
	int f = type_is_float(t), s = type_is_signed(t);
	if (!f && (op == T_SLASH || op == T_PERCENT)) return int_divide(op, a, b, t);
	if (!f && !gen_unchecked && !wrapping_now && arith_tok != NONE && (op == T_PLUS || op == T_MINUS || op == T_STAR)) return checked(op, a, b, t);
	switch (op) {
	case T_PLUS: return tyg_bin(P, f ? TYG_FADD : TYG_ADD, a, b);
	case T_MINUS: return tyg_bin(P, f ? TYG_FSUB : TYG_SUB, a, b);
	case T_STAR: return tyg_bin(P, f ? TYG_FMUL : TYG_MUL, a, b);
	case T_SLASH: return tyg_bin(P, f ? TYG_FDIV : s ? TYG_SDIV : TYG_UDIV, a, b);
	case T_PERCENT: return tyg_bin(P, s ? TYG_SREM : TYG_UREM, a, b);
	case T_AMP: return tyg_bin(P, TYG_AND, a, b);
	case T_PIPE: return tyg_bin(P, TYG_OR, a, b);
	case T_CARET: return tyg_bin(P, TYG_XOR, a, b);
	case T_SHL: return tyg_bin(P, TYG_SHL, a, b);
	case T_SHR: return tyg_bin(P, s ? TYG_ASHR : TYG_LSHR, a, b);
	}
	return a;
}

static GV gen_bin(u32 n) {
	int op = NX(n);
	if (op == T_AND || op == T_OR) {
		tyg_addr r = temp(T_BOOL_ID);
		tyg_val a = gen_value(NA(n)).v;
		tyg_store(P, TYG_I8, r, a, 0);
		tyg_block more = tyg_block_new(P), done = tyg_block_new(P);
		if (op == T_AND) tyg_branch(P, a, more, done); else tyg_branch(P, a, done, more);
		tyg_block_set(P, more);
		tyg_val b = gen_value(NB(n)).v;
		tyg_store(P, TYG_I8, r, b, 0);
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return gv_val(tyg_load(P, TYG_I8, r, 0));
	}
	GV a = gen_value(NA(n));
	GV b = gen_value(NB(n));
	arith_tok = NT(n);
	if (op == T_SHL || op == T_SHR) return gv_val(arith(op, a.v, num_convert(b.v, vtype(NB(n)), node_type[n]), node_type[n]));
	if (op == T_EQEQ || op == T_NE || op == T_LT || op == T_LE || op == T_GT || op == T_GE) {
		TypeId t = vtype(NA(n));
		if (types.v[t].kind == TY_STR) {
			tyg_val c = rtcall("rt_str_cmp", 'l', "pp", tyg_addr_of(P, a.a), tyg_addr_of(P, b.a));
			return gv_val(tyg_cmp(P, cmp_cond(op, T_INT_ID), c, ic(0)));
		}
		if (!is_scalar(t)) {
			/* optionals compared with none, and payload-less enums compare their tags */
			tyg_val ta = tyg_load(P, TYG_I32, a.a, 0), tb = tyg_load(P, TYG_I32, b.a, 0);
			return gv_val(tyg_cmp(P, op == T_EQEQ ? TYG_EQ : TYG_NE, ta, tb));
		}
		return gv_val(tyg_cmp(P, cmp_cond(op, t), a.v, b.v));
	}
	return gv_val(arith(op, a.v, b.v, node_type[n]));
}

/* Arguments evaluate left to right as written. Nodes are numbered in source order, so
   sorting by node id gives that order; defaults (declared elsewhere) come last. */
static void source_order(const u32 *args, u32 n, const u8 *is_default, u32 *order) {
	for (u32 i = 0; i < n; i++) order[i] = i;
	for (u32 i = 1; i < n; i++) {
		u32 x = order[i], j = i;
		while (j > 0) {
			u32 y = order[j - 1];
			u32 kx = args[x] == NONE ? UINT32_MAX : (is_default && is_default[x]) ? UINT32_MAX - 1 : args[x];
			u32 ky = args[y] == NONE ? UINT32_MAX : (is_default && is_default[y]) ? UINT32_MAX - 1 : args[y];
			if (ky <= kx) break;
			order[j] = y; j--;
		}
		order[j] = x;
	}
}

/* a value kept for later: aggregates are copied so later arguments cannot change them */
static GV hold(GV g, TypeId t) {
	if (!g.mem || g.dead) return g;
	tyg_addr a = temp(t);
	if (tsize(t)) tyg_copy(P, a, g.a, tsize(t));
	return gv_mem(a);
}

/* store the field values of a struct literal into a, in source order */
static void gen_field_inits(TypeId t, tyg_addr a, u32 rec) {
	u32 cnt = types.v[t].count;
	u32 small[2 * 64], *args = small, *order = small + 64;
	if (cnt > 64) { args = xrealloc(NULL, 2 * cnt * sizeof *args); order = args + cnt; }
	for (u32 i = 0; i < cnt; i++) args[i] = extra.v[rec + i];
	if (cnt) source_order(args, cnt, NULL, order);
	for (u32 k = 0; k < cnt; k++) {
		u32 i = order[k];
		if (args[i] == NONE) continue;
		TField f = tfields.v[types.v[t].fields + i];
		GV v = gen_value(args[i]);
		if (tsize(f.type)) store(addr_off(a, f.offset), v, f.type);
	}
	if (args != small) free(args);
}

static GV gen_construct(u32 n) {
	TypeId t = node_type[n];
	tyg_addr a = temp(t);
	if (tsize(t)) tyg_zero(P, a, tsize(t));
	gen_field_inits(t, a, node_aux[n]);
	return gv_mem(a);
}

static GV gen_strlit(StrId s) {
	tyg_addr a = temp(T_STR_ID);
	tyg_store(P, TYG_I64, a, str_ptr(s), 0);
	tyg_store(P, TYG_I64, addr_off(a, 8), ic(str_len(s)), 0);
	return gv_mem(a);
}

/* debug builds: a #cast to an integer type panics when the value does not fit */
static void cast_check(tyg_val v, TypeId from, TypeId to, u32 tok) {
	if (widen_fits(from, to)) return;
	int tb = type_bits(to), ts = type_is_signed(to);
	char msg[96]; snprintf(msg, sizeof msg, "%s(x): the value does not fit", type_str(to));
	if (type_is_float(from)) {
		/* in range, and not NaN: lo <= x < hi */
		double lo = ts ? -ldexp(1.0, tb - 1) : 0.0, hi = ts ? ldexp(1.0, tb - 1) : ldexp(1.0, tb);
		tyg_scalar fs = sc(from);
		tyg_val x = v;
		tyg_val c1 = tyg_cmp(P, TYG_FGE, x, tyg_fconst(P, fs, lo));
		tyg_val c2 = tyg_cmp(P, TYG_FLT, x, tyg_fconst(P, fs, hi));
		check_or_panic(tyg_bin(P, TYG_AND, c1, c2), tok, msg);
		return;
	}
	/* integers: widen to 64 bits with the source's sign, compare against the target's range */
	tyg_val x = num_convert(v, from, type_is_signed(from) ? T_INT_ID : T_U64_ID);
	int fs = type_is_signed(from);
	tyg_val ok;
	if (ts) {
		i64 lo = tb == 64 ? INT64_MIN : -(1ll << (tb - 1)), hi = tb == 64 ? INT64_MAX : (1ll << (tb - 1)) - 1;
		if (fs) ok = tyg_bin(P, TYG_AND, tyg_cmp(P, TYG_SGE, x, ic(lo)), tyg_cmp(P, TYG_SLE, x, ic(hi)));
		else ok = tyg_cmp(P, TYG_ULE, x, ic(hi));
	} else {
		u64 hi = tb == 64 ? UINT64_MAX : (1ull << tb) - 1;
		if (fs) ok = tyg_bin(P, TYG_AND, tyg_cmp(P, TYG_SGE, x, ic(0)), tyg_cmp(P, TYG_ULE, x, ic((i64)hi)));
		else ok = tyg_cmp(P, TYG_ULE, x, ic((i64)hi));
	}
	check_or_panic(ok, tok, msg);
}

static int has_value_type(TypeId t);
static tyg_val reloc_table(TypeId t);
static int has_buffer(TypeId t) {
	switch (types.v[t].kind) { case TY_ARRAY: case TY_SLICE: case TY_STR: case TY_STRING: case TY_POOL: case TY_MAP: return 1; }
	return 0;
}
/* in(dest): an address in the memory dest stands for, and *buf the buffer's when dest is or points at
   a container (its first word), else 0. A global of another type has no arena block, and 0, outside
   the image, means depth 0. */
static tyg_val in_dest(u32 d, tyg_val *buf) {
	TypeId t = node_type[d];
	*buf = ic(0);
	switch (types.v[t].kind) {
	case TY_PTR: {
		tyg_val p = gen_value(d).v;
		if (has_buffer(types.v[t].a)) *buf = tyg_load(P, TYG_I64, tyg_at_val(p, 0), 0);
		return p;
	}
	case TY_MAP: case TY_CHANNEL: return gen_value(d).v;
	case TY_ARRAY: case TY_SLICE: case TY_STR: case TY_STRING: case TY_POOL: {
		tyg_addr a = to_mem(gen_value(d), t);
		*buf = tyg_load(P, TYG_I64, a, 0);
		return tyg_addr_of(P, a);
	}
	}
	return ic(0);
}

static GV gen_expr(u32 n) {
	if (node_cfl[n] & (C_FOLD | C_CAPTURE)) {
		if ((node_cfl[n] & C_CAPTURE) && n != acap_inside) return gen_expr_kept(n);
		if (node_cfl[n] & C_FOLD) {
			TypeId t = node_type[n];
			if (type_is_float(t)) { double d; memcpy(&d, &nums.v[node_aux[n]], 8); return gv_val(tyg_fconst(P, sc(t), d)); }
			return gv_val(tyg_iconst(P, sc(t), (i64)nums.v[node_aux[n]]));
		}
	}
	switch (NK(n)) {
	case N_INT: {
		u64 v = nums.v[NA(n)];
		TypeId t = node_type[n];
		if (type_is_float(t)) return gv_val(tyg_fconst(P, sc(t), (double)v));
		return gv_val(tyg_iconst(P, sc(t), (i64)v));
	}
	case N_FLOAT: { double d; memcpy(&d, &nums.v[NA(n)], 8); return gv_val(tyg_fconst(P, sc(node_type[n]), d)); }
	case N_CHAR: return gv_val(tyg_iconst(P, TYG_I8, (i64)nums.v[NA(n)]));
	case N_BOOL: return gv_val(tyg_iconst(P, TYG_I8, NX(n)));
	case N_STR: case N_EMBED: return gen_strlit(NA(n));
	case N_IDENT: case N_QUAL:
		if (node_cfl[n] & C_FNADDR) return gv_val(tyg_addr_of(P, tyg_at_sym(dsym[node_ref[n]], 0)));
		if (node_cfl[n] & C_BUILTIN) { tyg_addr a = temp(node_type[n]); tyg_zero(P, a, tsize(node_type[n])); return gv_mem(a); }
		if (node_cfl[n] & C_NARROW_PTR) return narrow_value(n, ident_addr(n));
		return load(gen_place(n), node_type[n]);
	case N_FIELDX:
		if (node_cfl[n] & C_NARROW_PTR) {
			tyg_addr a = (node_cfl[n] & C_AUTODEREF) ? tyg_at_val(gen_value(NA(n)).v, 0) : addr_of_expr(NA(n));
			return narrow_value(n, addr_off(a, field_off(n)));
		}
		return load(gen_place(n), node_type[n]);
	case N_INDEX: case N_DEREF: return load(gen_place(n), node_type[n]);
	case N_ADDR: {
		u32 in = NA(n);
		if ((node_cfl[n] & C_TEMP) || !gen_is_place(in)) return gv_val(tyg_addr_of(P, to_mem(gen_value(in), vtype(in))));
		return gv_val(tyg_addr_of(P, gen_place(in)));
	}
	case N_MARK: return gen_value(NA(n));
	case N_UN: {
		TypeId t = node_type[n];
		/* a negative literal is a constant, so -128 as i8 never goes through -MIN */
		if (NX(n) == T_MINUS && NK(NA(n)) == N_INT && type_is_int(t) && node_conv[NA(n)] == NONE)
			return gv_val(tyg_iconst(P, sc(t), (i64)(0 - nums.v[NA(NA(n))])));
		GV a = gen_value(NA(n));
		if (NX(n) == T_MINUS) {
			if (type_is_int(t) && type_is_signed(t) && !gen_unchecked) {
				/* -MIN does not fit */
				i64 min = type_bits(t) == 64 ? INT64_MIN : -(1ll << (type_bits(t) - 1));
				check_or_panic(tyg_cmp(P, TYG_NE, a.v, tyg_iconst(P, sc(t), min)), NT(n), "integer overflow");
			}
			return gv_val(tyg_un(P, type_is_float(t) ? TYG_FNEG : TYG_NEG, a.v));
		}
		if (NX(n) == T_NOT) return gv_val(tyg_bin(P, TYG_XOR, a.v, tyg_iconst(P, TYG_I8, 1)));
		return gv_val(tyg_un(P, TYG_NOT, a.v));
	}
	case N_BIN: return gen_bin(n);
	case N_CALL: case N_DOTCALL: return gen_call(n);
	case N_TYPEREF: { tyg_addr a = temp(node_type[n]); return gv_mem(a); }
	case N_IF: return gen_if(n, 1);
	case N_IFAS: return gen_ifas(n, 1);
	case N_IFLET: return gen_iflet(n, 1);
	case N_MATCH: return gen_match(n, 1);
	case N_ORELSE: return gen_orelse(n);
	case N_FIXEDLIT: case N_ARRAYLIT: {
		TypeId t = node_type[n], et = types.v[t].a;
		if (types.v[t].kind == TY_FIXED) {
			tyg_addr a = temp(t);
			u32 es = tsize(et);
			u32 first, cnt; int fill = 0;
			if (NK(n) == N_FIXEDLIT) { u32 rec = NB(n); fill = extra.v[rec] == 0; cnt = extra.v[rec + 1]; first = rec + 2; }
			else { cnt = NB(n); first = NA(n); }
			if (fill) {
				u32 e = extra.v[first];
				if (!es) { gen_value(e); return gv_mem(a); }
				if (NK(e) == N_INT && nums.v[NA(e)] == 0 && is_scalar(et) && !type_is_float(et)) { tyg_zero(P, a, tsize(t)); return gv_mem(a); }
				GV v = gen_value(e);
				tyg_local il = tyg_local_new(P, 8, 8);
				tyg_store(P, TYG_I64, tyg_at_local(il, 0), ic(0), 0);
				tyg_block head = tyg_block_new(P), body = tyg_block_new(P), done = tyg_block_new(P);
				tyg_jump(P, head);
				tyg_block_set(P, head);
				tyg_branch(P, tyg_cmp(P, TYG_SLT, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(types.v[t].b)), body, done);
				tyg_block_set(P, body);
				tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
				store(tyg_at_val(tyg_bin(P, TYG_ADD, tyg_addr_of(P, a), tyg_bin(P, TYG_MUL, iv, ic(es))), 0), v, et);
				tyg_store(P, TYG_I64, tyg_at_local(il, 0), tyg_bin(P, TYG_ADD, iv, ic(1)), 0);
				tyg_jump(P, head);
				tyg_block_set(P, done);
				return gv_mem(a);
			}
			for (u32 i = 0; i < cnt; i++) {
				GV v = gen_value(extra.v[first + i]);
				if (es) store(addr_off(a, (i64)i * es), v, et);
			}
			return gv_mem(a);
		}
		u32 cnt = NB(n), es = tsize(et);
		tyg_val p = rtcall("rt_alloc", 'p', "ll", ic((i64)cnt * es), ic(talign(et)));
		tyg_local pl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(pl, 0), p, 0);
		for (u32 i = 0; i < cnt; i++) {
			GV v = gen_value(extra.v[NA(n) + i]);
			tyg_val base = tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0);
			store(tyg_at_val(base, (i64)i * es), v, et);
		}
		tyg_addr a = temp(t);
		tyg_store(P, TYG_I64, a, tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0);
		tyg_store(P, TYG_I64, addr_off(a, 8), ic(cnt), 0);
		tyg_store(P, TYG_I64, addr_off(a, 16), ic(cnt), 0);
		return gv_mem(a);
	}
	case N_ANONLIT: {
		TypeId t = node_type[n];
		tyg_addr a = temp(t);
		if (tsize(t)) tyg_zero(P, a, tsize(t));
		gen_field_inits(t, a, node_aux[n]);
		return gv_mem(a);
	}
	case N_CAST: {
		GV v = gen_value(NB(n));
		TypeId from = vtype(NB(n)), to = node_type[n];
		if (NX(n) == 1) {
			tyg_scalar fs = sc(from), ts = sc(to);
			if (fs == ts) return v;
			int ff = fs == TYG_F32 || fs == TYG_F64, tf = ts == TYG_F32 || ts == TYG_F64;
			if (ff != tf) return gv_val(tyg_convert(P, TYG_BITCAST, ts, v.v));
			return v;
		}
		if (type_payloadless(from)) return gv_val(num_convert(tyg_load(P, TYG_I32, v.a, 0), T_I32_ID, to));
		if ((types.v[from].flags & TF_VARIANT) && type_is_int(to)) return gv_val(num_convert(tyg_iconst(P, TYG_I32, types.v[from].b), T_I32_ID, to));   /* int(Color.Green): the tag is known */
		if (NX(n) == 3) {   /* Color(n): checked, in every build, as a variant past the end has no meaning */
			tyg_val x = num_convert(v.v, from, T_INT_ID);
			check_or_panic(tyg_cmp(P, TYG_ULT, x, ic((i64)types.v[to].count)), NT(n), "no variant has this tag number");
			tyg_addr r = temp(to);
			tyg_store(P, TYG_I32, r, tyg_convert(P, TYG_TRUNC, TYG_I32, x), 0);
			return gv_mem(r);
		}
		/* u8(x) checks unless --unchecked; #cast never does: it keeps the low bits on purpose */
		if (NX(n) == 2 && !gen_unchecked && type_is_num(from) && type_is_int(to)) cast_check(v.v, from, to, NT(n));
		if (NX(n) == 2 && !gen_unchecked && types.v[from].kind == TY_F64 && types.v[to].kind == TY_F32) {
			/* a finite value past f32's range; NaN and infinity carry over */
			tyg_val x = v.v;
			tyg_val ax = tyg_select(P, tyg_cmp(P, TYG_FLT, x, tyg_fconst(P, TYG_F64, 0)), tyg_un(P, TYG_FNEG, x), x);
			tyg_val inf = tyg_fconst(P, TYG_F64, 1.0 / 0.0);
			tyg_val bad = tyg_bin(P, TYG_AND, tyg_cmp(P, TYG_FGT, ax, tyg_fconst(P, TYG_F64, 3.4028234663852886e38)), tyg_cmp(P, TYG_FLT, ax, inf));
			check_or_panic(tyg_cmp(P, TYG_EQ, bad, tyg_iconst(P, TYG_I8, 0)), NT(n), "f32(x): the value does not fit");
		}
		return gv_val(num_convert(v.v, from, to));
	}
	case N_HERE: {
		u32 t = here_tok != NONE ? here_tok : NT(n);
		tyg_addr a = temp(T_SOURCELOC);
		GV s = gen_strlit(file_str(t));
		tyg_copy(P, a, s.a, 16);
		tyg_store(P, TYG_I64, addr_off(a, 16), ic(line_of(t)), 0);
		return gv_mem(a);
	}
	case N_SIZEOF: return gv_val(ic(node_aux[n]));
	case N_UNSAFE: return gen_value(NA(n));
	case N_IN: {
		tyg_val buf, dest = in_dest(NA(n), &buf);
		tyg_val old = rtcall("rt_in_begin", 'l', "pppl", dest, buf, str_ptr(file_str(NT(n))), ic(line_of(NT(n))));
		tyg_local sl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(sl, 0), old, 0);
		scope_push(1, sl);
		GV v = gen_value(NB(n));
		cur_arena--;
		if (!terminated()) rtcall("rt_in_end", 'v', "l", tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0));
		return v;
	}
	case N_ARENA: {   /* arena { ... } as a value: moved out of the block's arena before the block ends */
		TypeId t = node_type[n];
		rtcall("rt_arena_push", 'v', "p", frame_top());
		scope_push(0, scope_old[0]);
		GV v = gen_block_value(NA(n));
		GV r = gv_val(0);
		if (!terminated()) {
			if (has_value_type(t)) {
				tyg_addr ra = temp(t);
				if (tsize(t)) store(ra, v, t);
				if (types.v[t].flags & TF_HOLDS_MEM)
					rtcall("rt_arena_yield", 'v', "pppl", tyg_addr_of(P, ra), reloc_table(t), str_ptr(file_str(NT(n))), ic(line_of(NT(n))));
				r = load(ra, t);
			}
			rtcall("rt_arena_pop", 'v', "");
		}
		cur_arena--;
		return r;
	}
	}
	fprintf(stderr, "internal: cannot generate node kind %d\n", NK(n));
	abort();
}

/* ---- calls ---- */
/* ---- clone(x): a table describing the type for rt_deep_copy (format in rt/rt.c) ---- */
enum { DC_NONE = 0xFFFFFFFFu, DC_STR = 1, DC_STRING, DC_ARRAY, DC_MAP, DC_STRUCT, DC_UNION, DC_MAYBE, DC_FIXED, DC_POOL, DC_PTR };

/* building a relocation table (a value moving between threads): pointers are kept but get a node,
   so the runtime can check they do not point into the memory that is going away */
static __thread int dt_reloc;

/* does a copy of this type have to allocate anything? pointers are shared, not copied */
static int deep_needed(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_STR: case TY_STRING: case TY_ARRAY: case TY_MAP: case TY_POOL: return 1;
	case TY_PTR: case TY_SLICE: case TY_THREAD: case TY_CHANNEL: return dt_reloc;
	case TY_OPT: case TY_FIXED: return deep_needed(ty->a);
	case TY_RESULT: return deep_needed(ty->a) || deep_needed(ty->b);
	case TY_STRUCT:
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}

typedef struct { u32 *w; u32 n, cap; TypeId *ty; u32 *at; u32 nty; } DeepTab;
static void dt_put(DeepTab *d, u32 x) { if (d->n == d->cap) { d->cap = d->cap ? d->cap * 2 : 64; d->w = xrealloc(d->w, d->cap * sizeof *d->w); } d->w[d->n++] = x; }

/* the node for type t, built once per table; a node is registered before its parts, so
   a type that holds an Array of itself ends in a back reference */
static u32 dt_node(DeepTab *d, TypeId t) {
	for (u32 i = 0; i < d->nty; i++) if (d->ty[i] == t) return d->at[i];
	u32 at = d->n;
	d->ty = xrealloc(d->ty, (d->nty + 1) * sizeof *d->ty); d->at = xrealloc(d->at, (d->nty + 1) * sizeof *d->at);
	d->ty[d->nty] = t; d->at[d->nty++] = at;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_STR: dt_put(d, DC_STR); break;
	case TY_STRING: dt_put(d, DC_STRING); break;
	case TY_PTR: case TY_SLICE: case TY_THREAD: case TY_CHANNEL: dt_put(d, DC_PTR); break;
	case TY_ARRAY: {
		TypeId et = ty->a;
		dt_put(d, DC_ARRAY); dt_put(d, tsize(et)); dt_put(d, 0); dt_put(d, talign(et) ? talign(et) : 1);
		u32 e = deep_needed(et) ? dt_node(d, et) : DC_NONE;
		d->w[at + 2] = e;
		break;
	}
	case TY_POOL: {
		TypeId et = ty->a;
		dt_put(d, DC_POOL); dt_put(d, tsize(et)); dt_put(d, 0); dt_put(d, talign(et) ? talign(et) : 1);
		u32 e = deep_needed(et) ? dt_node(d, et) : DC_NONE;
		d->w[at + 2] = e;
		break;
	}
	case TY_MAP: {
		TypeId vt = ty->b;
		dt_put(d, DC_MAP); dt_put(d, types.v[ty->a].kind == TY_STR); dt_put(d, tsize(vt)); dt_put(d, 0);
		u32 e = deep_needed(vt) ? dt_node(d, vt) : DC_NONE;
		d->w[at + 3] = e;
		break;
	}
	case TY_STRUCT: {
		u32 n = 0;
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) n++;
		dt_put(d, DC_STRUCT); dt_put(d, n);
		for (u32 i = 0; i < 2 * n; i++) dt_put(d, 0);
		u32 k = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[ty->fields + i];
			if (!deep_needed(f.type)) continue;
			u32 e = dt_node(d, f.type);
			d->w[at + 2 + 2 * k] = f.offset; d->w[at + 3 + 2 * k] = e; k++;
		}
		break;
	}
	case TY_UNION: case TY_ERRSET: {
		u32 n = 0;
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) n++;
		dt_put(d, DC_UNION); dt_put(d, ty->payload_off); dt_put(d, n);
		for (u32 i = 0; i < 2 * n; i++) dt_put(d, 0);
		u32 k = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TypeId vt = tfields.v[ty->fields + i].type;
			if (!deep_needed(vt)) continue;
			u32 e = dt_node(d, vt);
			d->w[at + 3 + 2 * k] = ty->kind == TY_ERRSET ? types.v[vt].tag : i; d->w[at + 4 + 2 * k] = e; k++;
		}
		break;
	}
	case TY_RESULT: {
		/* a union node: tag 0 is ok (a), tag 1 is err (b) */
		TypeId pt[2] = { ty->a, ty->b };
		u32 n = deep_needed(pt[0]) + deep_needed(pt[1]);
		dt_put(d, DC_UNION); dt_put(d, ty->payload_off); dt_put(d, n);
		for (u32 i = 0; i < 2 * n; i++) dt_put(d, 0);
		u32 k = 0;
		for (u32 i = 0; i < 2; i++) {
			if (!deep_needed(pt[i])) continue;
			u32 e = dt_node(d, pt[i]);
			d->w[at + 3 + 2 * k] = i; d->w[at + 4 + 2 * k] = e; k++;
		}
		break;
	}
	case TY_FIXED: {
		dt_put(d, DC_FIXED); dt_put(d, ty->b); dt_put(d, tsize(ty->a)); dt_put(d, 0);
		u32 e = dt_node(d, ty->a);
		d->w[at + 3] = e;
		break;
	}
	case TY_OPT: {
		dt_put(d, DC_MAYBE); dt_put(d, ty->payload_off); dt_put(d, 0);
		u32 e = dt_node(d, ty->a);
		d->w[at + 2] = e;
		break;
	}
	default: dt_put(d, 0); break;
	}
	return at;
}

/* the table of t, as read-only data in this module; its root node is at word 0 */
static __thread tyg_sym *deep_syms; static __thread u32 deep_syms_cap;
static tyg_val deep_table(TypeId t) {
	if (t >= deep_syms_cap) {
		u32 nc = t + 256;
		deep_syms = xrealloc(deep_syms, nc * sizeof *deep_syms);
		for (u32 i = deep_syms_cap; i < nc; i++) deep_syms[i] = TYG_NO_SYM;
		deep_syms_cap = nc;
	}
	if (deep_syms[t] == TYG_NO_SYM) {
		DeepTab d = {0};
		dt_node(&d, t);
		char name[32]; snprintf(name, sizeof name, ".Ldeep%u", t);
		tyg_sym sym = tyg_symbol(M, name, 0);
		tyg_data(M, sym, TYG_SECTION_RODATA, d.w, d.n * 4, 4);   /* tinygen keeps the buffer; d.w is never freed */
		free(d.ty); free(d.at);
		deep_syms[t] = sym;
	}
	return tyg_addr_of(P, tyg_at_sym(deep_syms[t], 0));
}
static i64 deep_root(TypeId t) { (void)t; return 0; }

/* the relocation table of t, or 0 when a value of t moves between threads as plain bytes */
static __thread tyg_sym *reloc_syms; static __thread u32 reloc_syms_cap;
static tyg_val reloc_table(TypeId t) {
	dt_reloc = 1;
	int need = deep_needed(t);
	if (need && t >= reloc_syms_cap) {
		u32 nc = t + 256;
		reloc_syms = xrealloc(reloc_syms, nc * sizeof *reloc_syms);
		for (u32 i = reloc_syms_cap; i < nc; i++) reloc_syms[i] = TYG_NO_SYM;
		reloc_syms_cap = nc;
	}
	if (need && reloc_syms[t] == TYG_NO_SYM) {
		DeepTab d = {0};
		dt_node(&d, t);
		char name[32]; snprintf(name, sizeof name, ".Lreloc%u", t);
		tyg_sym sym = tyg_symbol(M, name, 0);
		tyg_data(M, sym, TYG_SECTION_RODATA, d.w, d.n * 4, 4);
		free(d.ty); free(d.at);
		reloc_syms[t] = sym;
	}
	dt_reloc = 0;
	return need ? tyg_addr_of(P, tyg_at_sym(reloc_syms[t], 0)) : ic(0);
}

static GV gen_builtin(u32 n, int bi);
static GV gen_inline(u32 call, u32 for_node);
static GV gen_block_run(u32 call);

static void push_arg(tyg_arg *args, int *na, GV g, TypeId t) {
	memset(&args[*na], 0, sizeof args[*na]);
	if (is_scalar(t)) args[*na].val = g.v;
	else args[*na].mem = g.a;
	(*na)++;
}

/* a call through a *fn value: the callee is any expression of that type, the arguments positional */
static GV gen_fnptr_call(u32 n) {
	u32 callee = NA(n);
	TypeId ft = node_type[callee];
	Type *t = &types.v[ft];
	tyg_val fp = gen_value(callee).v;
	u32 rec = node_aux[n], np = t->count > 64 ? 64 : t->count;
	tyg_arg args[64]; int na = 0; GV vals[64];
	const tyg_type *ps[64];
	for (u32 i = 0; i < np; i++) {
		TypeId pt = tfields.v[t->fields + i].type;
		u32 a = extra.v[rec + i];
		if (types.v[pt].kind == TY_PTR) vals[i] = gv_val(gen_ptr_arg(a));
		else vals[i] = np > 1 ? hold(gen_value(a), pt) : gen_value(a);
		ps[i] = tgtype(pt);
	}
	for (u32 i = 0; i < np; i++) {
		TypeId pt = tfields.v[t->fields + i].type;
		if (types.v[pt].kind == TY_PTR) { memset(&args[na], 0, sizeof args[na]); args[na++].val = vals[i].v; }
		else push_arg(args, &na, vals[i], pt);
	}
	if (gen_shadow) trace_line(NT(n));
	TypeId rt = t->b;
	tyg_sig *sg = tyg_sig_new(M, tgtype(rt), ps, (int)np, rt == T_NEVER_ID ? TYG_SIG_NORETURN : 0);
	tyg_callee c = tyg_indirect(fp);
	if (is_scalar(rt)) return gv_val(tyg_call(P, sg, c, args, na, NULL, NULL));
	if (rt == T_NOTHING_ID || rt == T_NEVER_ID) {
		tyg_call(P, sg, c, args, na, NULL, NULL);
		if (rt == T_NEVER_ID) tyg_unreachable(P);
		return gv_val(0);
	}
	tyg_addr r = temp(rt);
	tyg_call(P, sg, c, args, na, NULL, &r);
	return gv_mem(r);
}

static GV gen_call(u32 n) {
	if (node_cfl[n] & C_BUILTIN) return gen_builtin(n, (int)node_ref[n]);
	if (node_cfl[n] & C_FNCALL) return gen_fnptr_call(n);
	if (node_cfl[n] & C_BLOCKCALL) return gen_block_run(n);
	if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF) return gen_construct(n);
	if (node_cfl[n] & C_INLINE) return gen_inline(n, NONE);
	u32 d = node_ref[n];
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[n];
	tyg_arg args[64]; int na = 0;
	u32 an[64], order[64]; u8 isdef[64]; GV vals[64];
	u32 np = s->np > 64 ? 64 : s->np;
	for (u32 i = 0; i < np; i++) { an[i] = extra.v[rec + i]; isdef[i] = an[i] == sparams.v[s->pstart + i].def; }
	if (np) source_order(an, np, isdef, order);
	for (u32 k = 0; k < np; k++) {
		u32 i = order[k];
		TypeId pt = sparams.v[s->pstart + i].type;
		u32 save = here_tok;
		if (isdef[i]) here_tok = NT(n);
		if (types.v[pt].kind == TY_PTR) vals[i] = gv_val(gen_ptr_arg(an[i]));
		else vals[i] = np > 1 ? hold(gen_value(an[i]), pt) : gen_value(an[i]);
		here_tok = save;
	}
	for (u32 i = 0; i < np; i++) {
		TypeId pt = sparams.v[s->pstart + i].type;
		if (types.v[pt].kind == TY_PTR) { memset(&args[na], 0, sizeof args[na]); args[na++].val = vals[i].v; }
		else push_arg(args, &na, vals[i], pt);
	}
	if (gen_shadow) trace_line(NT(n));
	TypeId rt = s->ret;
	tyg_sig *sg = sig_of(decls.v[d].aux);
	if (is_scalar(rt)) return gv_val(tyg_call(P, sg, tyg_direct(dsym[d]), args, na, NULL, NULL));
	if (rt == T_NOTHING_ID || rt == T_NEVER_ID) {
		tyg_call(P, sg, tyg_direct(dsym[d]), args, na, NULL, NULL);
		if (rt == T_NEVER_ID) tyg_unreachable(P);
		return gv_val(0);
	}
	tyg_addr r = temp(rt);
	tyg_call(P, sg, tyg_direct(dsym[d]), args, na, NULL, &r);
	return gv_mem(r);
}

/* inline expansion: the callee's body in place, its parameters bound to the arguments */
static GV gen_inline(u32 call, u32 for_node) {
	u32 d = node_ref[call];
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[call];
	u32 np = s->np > 64 ? 64 : s->np;
	/* evaluate the arguments in the caller's bindings first */
	Store vals[64]; int isblock[64];
	u32 an[64], order[64]; u8 isdef[64];
	for (u32 i = 0; i < np; i++) {
		isblock[i] = types.v[sparams.v[s->pstart + i].type].kind == TY_BLOCK;
		an[i] = isblock[i] ? NONE : extra.v[rec + i];
		isdef[i] = !isblock[i] && an[i] == sparams.v[s->pstart + i].def;
	}
	if (np) source_order(an, np, isdef, order);
	for (u32 k = 0; k < np; k++) {
		u32 i = order[k];
		TypeId pt = sparams.v[s->pstart + i].type;
		if (isblock[i]) continue;
		u32 a = an[i];
		u32 save = here_tok;
		if (a == sparams.v[s->pstart + i].def) here_tok = NT(call);
		tyg_local l = tyg_local_new(P, tsize(pt) ? tsize(pt) : 1, talign(pt));
		if (types.v[pt].kind == TY_PTR) tyg_store(P, TYG_I64, tyg_at_local(l, 0), gen_ptr_arg(a), 0);
		else store(tyg_at_local(l, 0), gen_value(a), pt);
		here_tok = save;
		vals[i].kind = ST_LOCAL; vals[i].base = l;
	}
	u32 lo = s->local_first, hi = s->local_end;
	Store *saved = xrealloc(NULL, (hi - lo + 1) * sizeof(Store));
	u32 *savedb = xrealloc(NULL, (hi - lo + 1) * sizeof(u32));
	memcpy(saved, dstore + lo, (hi - lo) * sizeof(Store));
	memcpy(savedb, dbind + lo, (hi - lo) * sizeof(u32));
	for (u32 i = 0; i < np; i++) {
		u32 pd = sparams.v[s->pstart + i].decl;
		if (!isblock[i]) { dstore[pd] = vals[i]; continue; }
		u32 a0 = (for_node != NONE && i == np - 1) ? NONE : extra.v[rec + i];
		if (a0 != NONE && NK(a0) == N_IDENT) { dbind[pd] = dbind[node_ref[a0]]; continue; }  /* a block passed on */
		BlockBind b;
		b.frame = cur_frame; b.bt = sparams.v[s->pstart + i].type;
		if (for_node != NONE && i == np - 1) {
			u32 frec = NA(for_node);
			u32 nv = extra.v[frec];
			b.body = extra.v[frec + 2 + nv];
			b.drec = node_aux[for_node] + 2; b.np = nv;
		} else {
			u32 a = extra.v[rec + i];
			u32 brec = NA(a);
			b.np = extra.v[brec];
			b.body = extra.v[brec + 1 + b.np];
			b.drec = node_aux[a];
		}
		vpush(binds, b);
		dbind[pd] = binds.n - 1;
	}
	if (inline_depth == 0 && toks.v[decls.v[d].tok].mod != trace_mod) anchor_call(NT(call));
	TypeId rt = s->ret;
	Frame f; memset(&f, 0, sizeof f);
	f.is_inline = 1; f.exit = tyg_block_new(P); f.ret = rt; f.arena = cur_arena;
	if (rt != T_NOTHING_ID && rt != T_NEVER_ID) { f.has_result = 1; f.result = temp(rt); }
	vpush(frames, f);
	u32 old = cur_frame; cur_frame = frames.n - 1;
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	inline_depth++;
	gen_block(body);
	inline_depth--;
	Frame fr = frames.v[cur_frame];
	if (!terminated()) {
		if (fr.has_result && types.v[rt].kind == TY_RESULT && types.v[rt].a == T_NOTHING_ID) tyg_zero(P, fr.result, tsize(rt));   /* ok() */
		tyg_jump(P, fr.exit);
	}
	tyg_block_set(P, fr.exit);
	cur_frame = old; frames.n--;
	memcpy(dstore + lo, saved, (hi - lo) * sizeof(Store));
	memcpy(dbind + lo, savedb, (hi - lo) * sizeof(u32));
	free(saved); free(savedb);
	if (fr.has_result) return load(fr.result, rt);
	return gv_val(0);
}

static GV run_block(BlockBind b, Store *vals, u32 cnt);
static GV gen_block_run(u32 call) {
	u32 pd = node_ref[call];
	BlockBind b = binds.v[dbind[pd]];
	u32 rec = node_aux[call];
	Type *bt = &types.v[b.bt];
	u32 cnt = bt->count;
	Store vals[16];
	for (u32 i = 0; i < cnt && i < 16; i++) {
		TypeId pt = tfields.v[types.v[b.bt].fields + i].type;
		u32 a = extra.v[rec + i];
		tyg_local l = tyg_local_new(P, tsize(pt) ? tsize(pt) : 1, talign(pt));
		if (types.v[pt].kind == TY_PTR) tyg_store(P, TYG_I64, tyg_at_local(l, 0), gen_ptr_arg(a), 0);
		else store(tyg_at_local(l, 0), gen_value(a), pt);
		vals[i].kind = ST_LOCAL; vals[i].base = l;
	}
	return run_block(b, vals, cnt);
}

/* one run of a block, its parameters already in locals */
static GV run_block(BlockBind b, Store *vals, u32 cnt) {
	for (u32 i = 0; i < cnt && i < b.np; i++) { u32 bd = extra.v[b.drec + i]; if (bd != NONE) dstore[bd] = vals[i]; }
	GLoop g; memset(&g, 0, sizeof g);
	g.kind = GL_BLOCKRUN; g.label = NONE; g.frame = b.frame; g.cont = tyg_block_new(P); g.brk = -1; g.arena = cur_arena;
	vpush(gloops, g);
	u32 old = cur_frame; cur_frame = b.frame;
	TypeId rt = types.v[b.bt].b;
	GV res = gv_val(0);
	tyg_addr ra; int has = rt != T_NOTHING_ID && rt != NONE;
	if (has) ra = temp(rt);
	if (has) { GV v = gen_block_value(b.body); if (!terminated()) store(ra, v, rt); }
	else gen_block(b.body);
	tyg_block cont = gloops.v[gloops.n - 1].cont;
	if (!terminated()) tyg_jump(P, cont);
	tyg_block_set(P, cont);
	cur_frame = old; gloops.n--;
	if (has) res = load(ra, rt);
	return res;
}

/* ---- branches ---- */
static int is_stmt_node(u32 n) {
	switch (NK(n)) { case N_RETURN: case N_BREAK: case N_CONTINUE: case N_SET: case N_LET: case N_LOOP: case N_WHILE: case N_FOR: case N_ARENA: case N_IFLET: case N_IFAS: return 1; }
	return 0;
}

static void gen_branch(u32 b, tyg_addr *res, TypeId rt) {
	if (NK(b) == N_BLOCK) {
		if (res) { GV v = gen_block_value(b); if (!terminated()) store(*res, v, rt); }
		else gen_block(b);
		return;
	}
	if (is_stmt_node(b)) { gen_stmt(b); return; }
	if (NK(b) == N_IF && !res) { gen_if(b, 0); return; }
	if (NK(b) == N_MATCH && !res) { gen_match(b, 0); return; }
	GV v = gen_value(b);
	if (res && !terminated()) store(*res, v, rt);
}

static int has_value_type(TypeId t) { return t != T_NOTHING_ID && t != T_NEVER_ID && t != T_BAD_ID && t != NONE; }

static GV gen_if(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res; if (val) res = temp(rt);
	u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	if (node_cfl[n] & (C_IF_THEN | C_IF_ELSE)) {   /* a build constant: only the live arm, the condition has no effects */
		u32 arm = (node_cfl[n] & C_IF_THEN) ? then : els;
		tyg_block jb = tyg_block_new(P);
		if (arm != NONE) gen_branch(arm, val ? &res : NULL, rt);
		if (!terminated()) tyg_jump(P, jb);
		tyg_block_set(P, jb);
		if (val) return load(res, rt);
		return gv_val(0);
	}
	tyg_val c = gen_value(NA(n)).v;
	tyg_block tb = tyg_block_new(P), eb = tyg_block_new(P), jb = tyg_block_new(P);
	tyg_branch(P, c, tb, eb);
	tyg_block_set(P, tb);
	gen_branch(then, val ? &res : NULL, rt);
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, eb);
	if (els != NONE) gen_branch(els, val ? &res : NULL, rt);
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, jb);
	if (val) return load(res, rt);
	return gv_val(0);
}

static tyg_addr scrut_addr(u32 scrut, TypeId *u) {
	TypeId t = node_type[scrut];
	if (types.v[t].kind == TY_PTR) { *u = types.v[t].a; return tyg_at_val(gen_value(scrut).v, 0); }
	*u = t;
	if (gen_is_place(scrut)) return gen_place(scrut);
	return to_mem(gen_value(scrut), t);
}

static void bind_copy(u32 d, tyg_addr src, TypeId t) {
	tyg_addr l = temp(t);
	if (tsize(t)) tyg_copy(P, l, src, tsize(t));
	dstore[d].kind = ST_LOCAL; dstore[d].base = l.base;
}

static GV gen_match(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res; if (val) res = temp(rt);
	TypeId u;
	tyg_addr ua = scrut_addr(NA(n), &u);
	/* keep the address in a local: arms may re-evaluate places, but the own binding copies from here */
	tyg_local ul = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(ul, 0), tyg_addr_of(P, ua), 0);
	tyg_val tag = tyg_load(P, TYG_I32, ua, 0);
	u32 rec = NB(n);
	u32 narms = extra.v[rec + 1];
	i64 vals[256]; tyg_block tg[256]; u32 nv = 0;
	tyg_block def = tyg_block_new(P), join = tyg_block_new(P);
	tyg_block arm_blocks[256];
	int else_arm = -1;
	for (u32 i = 0; i < narms && i < 256; i++) {
		u32 arm = extra.v[rec + 2 + i];
		arm_blocks[i] = tyg_block_new(P);
		if (NX(arm)) { else_arm = (int)i; continue; }
		vals[nv] = node_aux[arm]; tg[nv] = arm_blocks[i]; nv++;
	}
	if (else_arm >= 0) def = arm_blocks[else_arm];
	if (nv) tyg_switch(P, tyg_convert(P, TYG_SEXT, TYG_I64, tag), (int)nv, vals, tg, def);
	else tyg_jump(P, def);
	for (u32 i = 0; i < narms && i < 256; i++) {
		u32 arm = extra.v[rec + 2 + i];
		tyg_block_set(P, arm_blocks[i]);
		if (!NX(arm) && (NF(n) & F_OWN) && node_ref[arm] != NONE) {
			tyg_val base = tyg_load(P, TYG_I64, tyg_at_local(ul, 0), 0);
			bind_copy(node_ref[arm], tyg_at_val(base, types.v[u].payload_off), node_type[arm]);
		}
		gen_branch(NA(arm), val ? &res : NULL, rt);
		if (!terminated()) tyg_jump(P, join);
	}
	if (else_arm < 0) { tyg_block_set(P, def); tyg_unreachable(P); }
	tyg_block_set(P, join);
	if (val) return load(res, rt);
	return gv_val(0);
}

static GV gen_ifas(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res; if (val) res = temp(rt);
	TypeId u;
	tyg_addr ua = scrut_addr(NA(n), &u);
	tyg_local ul = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(ul, 0), tyg_addr_of(P, ua), 0);
	tyg_val tag = tyg_load(P, TYG_I32, ua, 0);
	u32 rec = NB(n);
	u32 then = extra.v[rec + 1], els = extra.v[rec + 2];
	tyg_block tb = tyg_block_new(P), eb = tyg_block_new(P), jb = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, node_aux[n])), tb, eb);
	tyg_block_set(P, tb);
	if (node_ref[n] != NONE) {
		tyg_val base = tyg_load(P, TYG_I64, tyg_at_local(ul, 0), 0);
		bind_copy(node_ref[n], tyg_at_val(base, types.v[u].payload_off), decls.v[node_ref[n]].type);
	}
	if (extra.v[rec + 3] != NONE) {   /* the guard: false goes to the else, as if the variant had not matched */
		tyg_block gb = tyg_block_new(P);
		tyg_branch(P, gen_value(extra.v[rec + 3]).v, gb, eb);
		tyg_block_set(P, gb);
	}
	gen_branch(then, val ? &res : NULL, rt);
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, eb);
	if (els != NONE) {
		if ((NF(n) & F_OWN) && node_aux[els] != NONE && NK(NA(n)) == N_IDENT) {
			tyg_val base = tyg_load(P, TYG_I64, tyg_at_local(ul, 0), 0);
			bind_copy(node_aux[els], tyg_at_val(base, 0), u);
		}
		gen_branch(els, val ? &res : NULL, rt);
	}
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, jb);
	if (val) return load(res, rt);
	return gv_val(0);
}

static GV gen_iflet(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int isval = as_value && has_value_type(rt);
	tyg_addr res; if (isval) res = temp(rt);
	u32 rec = NA(n);
	u32 val = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2];
	TypeId t = vtype(val);
	int via_ptr = types.v[t].kind == TY_PTR;   /* a pointer to the optional: bind a pointer to its payload */
	tyg_addr a;
	if (via_ptr) { a = tyg_at_val(gen_value(val).v, 0); t = types.v[t].a; }
	else if (gen_is_place(val)) a = gen_place(val);
	else a = to_mem(gen_value(val), t);
	tyg_local al = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(al, 0), tyg_addr_of(P, a), 0);
	int is_opt = types.v[t].kind == TY_OPT;
	tyg_val tag = tyg_load(P, TYG_I32, a, 0);
	tyg_block tb = tyg_block_new(P), eb = tyg_block_new(P), jb = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, is_opt ? 1 : 0)), tb, eb);
	tyg_block_set(P, tb);
	TypeId T = types.v[t].a;
	if (via_ptr) {
		tyg_addr pt = temp(decls.v[node_ref[n]].type);
		tyg_store(P, TYG_I64, pt, tyg_addr_of(P, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), types.v[t].payload_off)), 0);
		dstore[node_ref[n]].kind = ST_LOCAL; dstore[node_ref[n]].base = pt.base;
	} else bind_copy(node_ref[n], tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), types.v[t].payload_off), T);
	if (extra.v[rec + 4] != NONE) {   /* the guard: false goes to the else; no error is bound there (the parser refuses else e) */
		tyg_block gb = tyg_block_new(P);
		tyg_branch(P, gen_value(extra.v[rec + 4]).v, gb, eb);
		tyg_block_set(P, gb);
	}
	gen_branch(then, isval ? &res : NULL, rt);
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, eb);
	if (node_aux[n] != NONE) bind_copy(node_aux[n], tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), types.v[t].payload_off), types.v[t].b);
	if (els != NONE) gen_branch(els, isval ? &res : NULL, rt);
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, jb);
	if (isval) return load(res, rt);
	return gv_val(0);
}

static GV gen_orelse(u32 n) {
	u32 rec = NB(n);
	u32 kind = extra.v[rec], rhs = extra.v[rec + 2];
	TypeId lt = vtype(NA(n));
	TypeId T = node_type[n];
	tyg_addr a = to_mem(gen_value(NA(n)), lt);
	tyg_local al = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(al, 0), tyg_addr_of(P, a), 0);
	int is_opt = types.v[lt].kind == TY_OPT;
	tyg_addr res = temp(T);
	tyg_val tag = tyg_load(P, TYG_I32, a, 0);
	tyg_block okb = tyg_block_new(P), eb = tyg_block_new(P), jb = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, is_opt ? 1 : 0)), okb, eb);
	tyg_block_set(P, okb);
	if (tsize(T)) tyg_copy(P, res, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), types.v[lt].payload_off), tsize(T));
	tyg_jump(P, jb);
	tyg_block_set(P, eb);
	if (kind == ORELSE_EXPR) {
		if (is_stmt_node(rhs)) gen_stmt(rhs);
		else { GV v = gen_value(rhs); if (!terminated()) store(res, v, T); }
	} else {
		if (node_aux[n] != NONE) bind_copy(node_aux[n], tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), types.v[lt].payload_off), types.v[lt].b);
		GV v = gen_block_value(rhs);
		if (!terminated() && has_value_type(T)) store(res, v, T);
	}
	if (!terminated()) tyg_jump(P, jb);
	tyg_block_set(P, jb);
	return load(res, T);
}

static GV gen_block_value(u32 b) {
	if (NK(b) != N_BLOCK) return gen_value(b);
	u32 cnt = NB(b);
	for (u32 i = 0; i + 1 < cnt; i++) { if (terminated()) break; gen_stmt(extra.v[NA(b) + i]); }
	if (!cnt || terminated()) return dummy(node_type[b] == T_NEVER_ID ? T_INT_ID : node_type[b]);
	u32 last = extra.v[NA(b) + cnt - 1];
	if (NK(last) == N_EXPRSTMT) return gen_value(NA(last));
	gen_stmt(last);
	return gv_val(0);
}

/* ======================================================================
 * Statements
 * ====================================================================== */

static void pop_arenas(u32 to) {
	for (u32 i = cur_arena; i > to; i--) {
		if (scope_in[i - 1]) rtcall("rt_in_end", 'v', "l", tyg_load(P, TYG_I64, tyg_at_local(scope_old[i - 1], 0), 0));
		else rtcall("rt_arena_pop", 'v', "");
	}
}

static void gen_return(u32 n) {
	Frame *f = &frames.v[cur_frame];
	GV g = gv_val(0);
	int has = NA(n) != NONE;
	if (has) g = gen_value(NA(n));
	if (terminated()) return;
	f = &frames.v[cur_frame];
	pop_arenas(f->arena);
	if (f->is_inline) {
		if (has && f->has_result) store(f->result, g, f->ret);
		tyg_jump(P, f->exit);
		return;
	}
	trace_pop();
	if (!has || f->ret == T_NOTHING_ID) { tyg_ret(P, 0); return; }
	if (is_scalar(f->ret)) tyg_ret(P, g.v);
	else tyg_ret_mem(P, g.a);
}

static void gen_jump(u32 n, int is_break) {
	StrId label = NB(n);
	int target = -1;
	for (u32 i = gloops.n; i-- > 0;) {
		GLoop *l = &gloops.v[i];
		if (label != NONE) {
			if (l->kind == GL_LOOP && l->label == label && l->frame == cur_frame) {
				if (!is_break && l->inline_for) {
					/* continue on an inline for: end this run of its block */
					for (u32 j = i + 1; j < gloops.n; j++) if (gloops.v[j].kind == GL_BLOCKRUN) { target = (int)j; break; }
				} else target = (int)i;
				break;
			}
			continue;
		}
		if (is_break && l->kind == GL_BLOCKRUN) continue;
		if (is_break && l->inline_for) continue;
		target = (int)i;
		break;
	}
	if (target < 0) { tyg_unreachable(P); return; }
	GLoop *l = &gloops.v[target];
	pop_arenas(l->arena);
	tyg_jump(P, is_break ? l->brk : l->cont);
}

static void push_gloop(StrId label, tyg_block brk, tyg_block cont) {
	GLoop g; memset(&g, 0, sizeof g);
	g.kind = GL_LOOP; g.label = label; g.frame = cur_frame; g.brk = brk; g.cont = cont; g.arena = cur_arena;
	vpush(gloops, g);
}

static void set_decl_local(u32 d, TypeId t) {
	tyg_local l = tyg_local_new(P, tsize(t) ? tsize(t) : 1, talign(t));
	dstore[d].kind = ST_LOCAL; dstore[d].base = l;
}

enum { FK_RANGE, FK_ARRAY, FK_ARRAY_PTR, FK_MAP, FK_MAP_PTR, FK_STR, FK_FREE, FK_DRAIN, FK_INLINE, FK_SPLIT };
enum { FK_FIXED = 100, FK_FIXED_PTR };   /* for over a [N]T */
enum { FK_POOL = 102, FK_POOL_PTR, FK_POOL_FREE };   /* for over a Pool: pointers to the live slots; the last consumes it */
enum { FK_CHAN = 105 };   /* for over a Channel: received into the variable until closed and empty */
enum { FK_MAP_FREE = 106 };   /* for k, v in free(own m): the map consumed, each own value handed over */

/* address of a container header (Array, String, Str) or of a Map handle */
static tyg_val container_ptr(u32 a);
/* the same for an argument that may be passed by value (a String or Str parameter): a value is put in a temporary */
static tyg_val hdr_addr(u32 a) {
	TypeId t = vtype(a);
	if (types.v[t].kind == TY_PTR || (node_cfl[a] & C_ADDR) || (NK(a) == N_MARK && NX(a) == MARK_OWN)) return container_ptr(a);
	return tyg_addr_of(P, to_mem(gen_value(a), t));
}
static tyg_val container_ptr(u32 a) {
	if (NK(a) == N_MARK && NX(a) == MARK_OWN) {
		u32 in = NA(a);
		if (gen_is_place(in)) return tyg_addr_of(P, gen_place(in));
		return tyg_addr_of(P, to_mem(gen_value(in), node_type[in]));
	}
	return gen_ptr_arg(a);
}

static void gen_for(u32 n) {
	u32 rec = NA(n);
	u32 nv = extra.v[rec];
	u32 body = extra.v[rec + 2 + nv];
	StrId label = extra.v[rec + 3 + nv];
	u32 iter = extra.v[rec + 1 + nv];
	u32 drec = node_aux[n];
	int kind = (int)extra.v[drec];
	if (kind == FK_INLINE) {
		tyg_block after = tyg_block_new(P);
		push_gloop(label, after, after);
		gloops.v[gloops.n - 1].inline_for = 1;
		gen_inline(iter, n);
		gloops.n--;
		if (!terminated()) tyg_jump(P, after);
		tyg_block_set(P, after);
		return;
	}
	u32 vd[8];
	for (u32 k = 0; k < nv && k < 8; k++) vd[k] = extra.v[drec + 2 + k];
	u32 cont_node = extra.v[drec + 2 + nv];
	tyg_block head = tyg_block_new(P), bodyb = tyg_block_new(P), step = tyg_block_new(P), done = tyg_block_new(P);
	tyg_local i = tyg_local_new(P, 8, 8);
	tyg_local lim = tyg_local_new(P, 8, 8);
	tyg_local hp = tyg_local_new(P, 8, 8);   /* header pointer */
	tyg_local aux = tyg_local_new(P, 8, 8);
	for (u32 k = 0; k < nv; k++) set_decl_local(vd[k], decls.v[vd[k]].type);
	TypeId ct = NONE;
	switch (kind) {
	case FK_RANGE: {
		TypeId t = node_type[iter];
		tyg_val lo = gen_value(NA(iter)).v, hi = gen_value(NB(iter)).v;
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), num_convert(lo, t, T_INT_ID), 0);
		tyg_store(P, TYG_I64, tyg_at_local(lim, 0), num_convert(hi, t, T_INT_ID), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_branch(P, tyg_cmp(P, NX(iter) == T_DOTDOTEQ ? (type_is_signed(t) ? TYG_SLE : TYG_ULE) : (type_is_signed(t) ? TYG_SLT : TYG_ULT), iv, tyg_load(P, TYG_I64, tyg_at_local(lim, 0), 0)), bodyb, done);
		tyg_block_set(P, bodyb);
		tyg_store(P, sc(t), store_addr(dstore[vd[0]]), num_convert(tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0), T_INT_ID, t), 0);
		break;
	}
	case FK_ARRAY: case FK_ARRAY_PTR: case FK_STR: case FK_FREE: case FK_DRAIN: {
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), container_ptr(cont_node), 0);
		ct = node_type[NK(cont_node) == N_MARK ? NA(cont_node) : cont_node];
		if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		if (kind == FK_FREE) {
			/* the array is consumed: copy its header so later code cannot see it */
			tyg_addr h = temp(ct);
			tyg_copy(P, h, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0), 0), 24);
			tyg_store(P, TYG_I64, tyg_at_local(hp, 0), tyg_addr_of(P, h), 0);
		}
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), ic(0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		tyg_val len = tyg_load(P, TYG_I64, tyg_at_val(h, 8), 0);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, iv, len), bodyb, done);
		tyg_block_set(P, bodyb);
		TypeId et = kind == FK_STR ? T_U8_ID : types.v[ct].a;
		u32 es = tsize(et);
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0), es == 1 ? iv : tyg_bin(P, TYG_MUL, iv, ic(es)));
		u32 ev = vd[nv - 1];
		if (nv == 2) tyg_store(P, TYG_I64, store_addr(dstore[vd[0]]), iv, 0);
		if (kind == FK_ARRAY_PTR) tyg_store(P, TYG_I64, store_addr(dstore[ev]), ep, 0);
		else store(store_addr(dstore[ev]), load(tyg_at_val(ep, 0), et), et);
		break;
	}
	case FK_FIXED: case FK_FIXED_PTR: {
		/* hp: the address of the array; the length is a constant */
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), container_ptr(cont_node), 0);
		ct = node_type[cont_node];
		if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		TypeId et = types.v[ct].a;
		u32 es = tsize(et);
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), ic(0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, iv, ic(types.v[ct].b)), bodyb, done);
		tyg_block_set(P, bodyb);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0), es == 1 ? iv : tyg_bin(P, TYG_MUL, iv, ic(es)));
		u32 ev = vd[nv - 1];
		if (nv == 2) tyg_store(P, TYG_I64, store_addr(dstore[vd[0]]), iv, 0);
		if (kind == FK_FIXED_PTR) tyg_store(P, TYG_I64, store_addr(dstore[ev]), ep, 0);
		else store(store_addr(dstore[ev]), load(tyg_at_val(ep, 0), et), et);
		break;
	}
	case FK_MAP: case FK_MAP_PTR: case FK_MAP_FREE: {
		tyg_val mp;
		mp = tyg_load(P, TYG_I64, tyg_at_val(container_ptr(cont_node), 0), 0);
		ct = node_type[NK(cont_node) == N_MARK ? NA(cont_node) : cont_node]; if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), mp, 0);
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), ic(0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val m = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_block chk = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, iv, tyg_load(P, TYG_I64, tyg_at_val(m, 40), 0)), chk, done);
		tyg_block_set(P, chk);
		m = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val used = tyg_load(P, TYG_I8, tyg_at_val(tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 16), 0), iv), 0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_EQ, used, tyg_iconst(P, TYG_I8, 1)), bodyb, step);
		tyg_block_set(P, bodyb);
		TypeId kt = types.v[ct].a, vt = types.v[ct].b;
		m = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val kp = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 0), 0), tyg_bin(P, TYG_MUL, iv, ic(tsize(kt))));
		store(store_addr(dstore[vd[0]]), load(tyg_at_val(kp, 0), kt), kt);
		if (nv == 2) {
			tyg_val vp = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 8), 0), tyg_bin(P, TYG_MUL, iv, ic(tsize(vt))));
			if (kind == FK_MAP_PTR) tyg_store(P, TYG_I64, store_addr(dstore[vd[1]]), vp, 0);
			else store(store_addr(dstore[vd[1]]), load(tyg_at_val(vp, 0), vt), vt);
		}
		break;
	}
	case FK_POOL: case FK_POOL_PTR: case FK_POOL_FREE: {
		/* every slot handed out so far; the live ones have an odd generation. The variables: the handle and a
		   pointer to the element (the element itself when the pool is consumed) */
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), container_ptr(cont_node), 0);
		ct = node_type[NK(cont_node) == N_MARK ? NA(cont_node) : cont_node];
		if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), ic(0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_block chk = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, iv, hdr_field(h, 40)), chk, done);
		tyg_block_set(P, chk);
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val gen = tyg_load(P, TYG_I32, tyg_at_val(tyg_bin(P, TYG_ADD, hdr_field(h, 8), tyg_bin(P, TYG_MUL, iv, ic(4))), 0), 0);
		tyg_store(P, TYG_I64, tyg_at_local(aux, 0), tyg_convert(P, TYG_ZEXT, TYG_I64, gen), 0);
		tyg_branch(P, tyg_cmp(P, TYG_EQ, tyg_bin(P, TYG_AND, gen, tyg_iconst(P, TYG_I32, 1)), tyg_iconst(P, TYG_I32, 1)), bodyb, step);
		tyg_block_set(P, bodyb);
		TypeId et = types.v[ct].a;
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, hdr_field(h, 0), tyg_bin(P, TYG_MUL, iv, ic(tsize(et))));
		u32 ev = vd[nv - 1];
		if (nv == 2) tyg_store(P, TYG_I64, store_addr(dstore[vd[0]]), tyg_bin(P, TYG_OR, iv, tyg_bin(P, TYG_SHL, tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0), ic(32))), 0);
		if (kind == FK_POOL_FREE) store(store_addr(dstore[ev]), load(tyg_at_val(ep, 0), et), et);
		else tyg_store(P, TYG_I64, store_addr(dstore[ev]), ep, 0);
		break;
	}
	case FK_CHAN: {
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), tyg_load(P, TYG_I64, tyg_at_val(container_ptr(cont_node), 0), 0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		u32 ctok = NT(n);
		tyg_val ok = rtcall("rt_chan_recv", 'l', "pplpl", tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0), tyg_addr_of(P, store_addr(dstore[vd[0]])), ic(1),
			str_ptr(file_str(ctok)), ic(line_of(ctok)));
		tyg_branch(P, tyg_cmp(P, TYG_NE, ok, ic(0)), bodyb, done);
		tyg_block_set(P, bodyb);
		break;
	}
	case FK_SPLIT: {
		/* i: start of the piece, aux: its end */
		u32 rec2 = node_aux[iter];
		u32 s_node = extra.v[rec2 + 1], sep_node = extra.v[rec2 + 2];
		tyg_addr s = to_mem(gen_value(s_node), T_STR_ID);
		tyg_store(P, TYG_I64, tyg_at_local(hp, 0), tyg_addr_of(P, s), 0);
		tyg_local sepl = tyg_local_new(P, 1, 1);
		tyg_store(P, TYG_I8, tyg_at_local(sepl, 0), gen_value(sep_node).v, 0);
		tyg_store(P, TYG_I64, tyg_at_local(i, 0), ic(0), 0);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		tyg_val len = tyg_load(P, TYG_I64, tyg_at_val(h, 8), 0);
		tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		tyg_block find = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SLE, iv, len), find, done);
		tyg_block_set(P, find);
		/* aux = position of the next separator, or len */
		tyg_store(P, TYG_I64, tyg_at_local(aux, 0), iv, 0);
		tyg_block fh = tyg_block_new(P), fb = tyg_block_new(P), fn = tyg_block_new(P);
		tyg_jump(P, fh);
		tyg_block_set(P, fh);
		tyg_val j = tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0);
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, j, tyg_load(P, TYG_I64, tyg_at_val(h, 8), 0)), fb, bodyb);
		tyg_block_set(P, fb);
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		j = tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0);
		tyg_val c = tyg_load(P, TYG_I8, tyg_at_val(tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0), j), 0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_EQ, c, tyg_load(P, TYG_I8, tyg_at_local(sepl, 0), 0)), bodyb, fn);
		tyg_block_set(P, fn);
		tyg_store(P, TYG_I64, tyg_at_local(aux, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0), ic(1)), 0);
		tyg_jump(P, fh);
		tyg_block_set(P, bodyb);
		h = tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0);
		iv = tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0);
		j = tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0);
		tyg_addr part = store_addr(dstore[vd[0]]);
		tyg_store(P, TYG_I64, part, tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0), iv), 0);
		tyg_store(P, TYG_I64, addr_off(part, 8), tyg_bin(P, TYG_SUB, j, iv), 0);
		break;
	}
	}
	push_gloop(label, done, step);
	gen_block(body);
	gloops.n--;
	if (!terminated()) tyg_jump(P, step);
	tyg_block_set(P, step);
	/* Stop before incrementing the inclusive endpoint, including MAX_INT/MAX_UINT.
	   continue targets this check too. Bounds have already been evaluated once. */
	if (kind == FK_RANGE && NX(iter) == T_DOTDOTEQ) {
		tyg_block increment = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_EQ, tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0), tyg_load(P, TYG_I64, tyg_at_local(lim, 0), 0)), done, increment);
		tyg_block_set(P, increment);
	}
	if (kind == FK_SPLIT) tyg_store(P, TYG_I64, tyg_at_local(i, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(aux, 0), 0), ic(1)), 0);
	else tyg_store(P, TYG_I64, tyg_at_local(i, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(i, 0), 0), ic(1)), 0);
	tyg_jump(P, head);
	tyg_block_set(P, done);
	if (kind == FK_DRAIN) tyg_store(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hp, 0), 0), 8), ic(0), 0);
}

static void gen_set(u32 n) {
	u32 place = NA(n), val = NB(n);
	int op = NX(n);
	TypeId pt = node_type[place];
	if (op == T_EQ) {
		/* left to right: the place, then the value; the value is held so it cannot alias */
		if (NK(place) == N_INDEX && types.v[node_type[NA(place)]].kind == TY_MAP) map_insert_place = place;
		tyg_addr a = gen_place(place);
		map_insert_place = NONE;
		tyg_local al = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(al, 0), tyg_addr_of(P, a), 0);
		GV v = gen_value(val);
		if (terminated()) return;
		depth_check(v, pt, place_dest(place), tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), NT(n));
		store(tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), 0), v, pt);
		return;
	}
	tyg_addr a = gen_place(place);
	tyg_local al = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(al, 0), tyg_addr_of(P, a), 0);
	GV v = gen_value(val);
	tyg_val rhs = num_convert(v.v, vtype(val), pt);
	tyg_addr pa = tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), 0);
	tyg_val cur = tyg_load(P, sc(pt), pa, 0);
	int bop = op == T_PLUSEQ ? T_PLUS : op == T_MINUSEQ ? T_MINUS : op == T_STAREQ ? T_STAR : T_SLASH;
	arith_tok = NT(n);
	tyg_store(P, sc(pt), pa, arith(bop, cur, rhs, pt), 0);
}

static void gen_stmt(u32 n) {
	if (terminated()) return;
	{
		u32 line, col; tok_pos(NT(n), &line, &col);
		tyg_loc(P, mod_file[toks.v[NT(n)].mod], (int)line, (int)col);
	}
	switch (NK(n)) {
	case N_LET: {
		u32 d = node_ref[n];
		TypeId t = decls.v[d].type;
		GV v = gen_value(NA(n));
		if (terminated()) return;
		set_decl_local(d, t);
		if (tsize(t)) store(store_addr(dstore[d]), v, t);
		break;
	}
	case N_SET: gen_set(n); break;
	case N_IF: gen_if(n, 0); break;
	case N_MATCH: gen_match(n, 0); break;
	case N_IFAS: gen_ifas(n, 0); break;
	case N_IFLET: gen_iflet(n, 0); break;
	case N_BLOCK: gen_block(n); break;
	case N_LOOP: {
		tyg_block head = tyg_block_new(P), done = tyg_block_new(P);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		push_gloop(NB(n), done, head);
		gen_block(NA(n));
		gloops.n--;
		if (!terminated()) tyg_jump(P, head);
		tyg_block_set(P, done);
		break;
	}
	case N_WHILE: {
		u32 rec = NB(n);
		tyg_block head = tyg_block_new(P), body = tyg_block_new(P), done = tyg_block_new(P);
		tyg_jump(P, head);
		tyg_block_set(P, head);
		tyg_val c = gen_value(NA(n)).v;
		tyg_branch(P, c, body, done);
		tyg_block_set(P, body);
		push_gloop(extra.v[rec + 1], done, head);
		gen_block(extra.v[rec]);
		gloops.n--;
		if (!terminated()) tyg_jump(P, head);
		tyg_block_set(P, done);
		break;
	}
	case N_FOR: gen_for(n); break;
	case N_ARENA:
		rtcall("rt_arena_push", 'v', "p", frame_top());
		scope_push(0, scope_old[0]);
		gen_block(NA(n));
		if (!terminated()) rtcall("rt_arena_pop", 'v', "");
		cur_arena--;
		break;
	case N_BREAK: gen_jump(n, 1); break;
	case N_CONTINUE: gen_jump(n, 0); break;
	case N_RETURN: gen_return(n); break;
	case N_EXPRSTMT: {
		u32 e = NA(n);
		if (NK(e) == N_IF) gen_if(e, 0);
		else if (NK(e) == N_MATCH) gen_match(e, 0);
		else gen_value(e);
		break;
	}
	}
}

static void gen_block(u32 n) {
	if (NK(n) != N_BLOCK) { gen_branch(n, NULL, T_NOTHING_ID); return; }
	for (u32 i = 0; i < NB(n); i++) {
		if (terminated()) break;
		gen_stmt(extra.v[NA(n) + i]);
	}
}

/* ======================================================================
 * Builtins
 * ====================================================================== */

static __thread u32 bargs[32]; static __thread u32 bnargs;


/* a Str value from an argument that is a Str, a String, or a pointer to one */
static tyg_addr str_arg(u32 a) {
	TypeId t = vtype(a);
	if (types.v[t].kind == TY_PTR) return tyg_at_val(gen_value(a).v, 0);
	return to_mem(gen_value(a), t);
}

/* ---- printing: a Writer (std/string) on the stack, and each value's op_fmt called with it ---- */

/* op_fmt(x, &w) for the declaration d */
static void call_fmt(u32 d, GV x, TypeId pt, tyg_addr w) {
	tyg_arg args[2]; int na = 0;
	push_arg(args, &na, x, pt);
	memset(&args[na], 0, sizeof args[na]); args[na++].val = tyg_addr_of(P, w);
	tyg_call(P, sig_of(decls.v[d].aux), tyg_direct(dsym[d]), args, na, NULL, NULL);
}

static void put_lit(StrId text, tyg_addr w) { rtcall("rt_w_bytes", 'v', "ppl", tyg_addr_of(P, w), str_ptr(text), ic(str_len(text))); }

/* a value of type t into w through op: PR_BI | kind for a builtin type, PR_NAME for an enum tag's name,
   else its op_fmt decl */
static void put_value(GV g, TypeId t, u32 op, tyg_addr w) {
	Type *ty = &types.v[t];
	if (op == NONE) return;
	if (op & PR_BI) {
		tyg_val wp = tyg_addr_of(P, w);
		switch (op & ~PR_BI) {
		case PR_STR: rtcall("rt_w_bytes", 'v', "ppl", wp, tyg_load(P, TYG_I64, g.a, 0), tyg_load(P, TYG_I64, addr_off(g.a, 8), 0)); return;   /* a String's first two words are a Str */
		case PR_BOOL: rtcall("rt_w_bool", 'v', "pl", wp, num_convert(g.v, T_U8_ID, T_U64_ID)); return;
		case PR_INT: rtcall("rt_w_i64", 'v', "pl", wp, num_convert(g.v, t, T_INT_ID)); return;
		case PR_U64: rtcall("rt_w_u64", 'v', "pl", wp, g.v); return;
		case PR_F64: rtcall("rt_w_f64", 'v', "pdl", wp, g.v, ic(-1)); return;
		case PR_F32: rtcall("rt_w_f32", 'v', "pf", wp, g.v); return;
		case PR_HEX: rtcall("rt_w_hex", 'v', "pl", wp, g.v); return;
		case PR_QSTR: rtcall("rt_w_quoted", 'v', "ppl", wp, tyg_load(P, TYG_I64, g.a, 0), tyg_load(P, TYG_I64, addr_off(g.a, 8), 0)); return;
		case PR_FN: put_lit(intern_c("fn"), w); return;
		case PR_HANDLE: put_lit(intern_c("Handle("), w); rtcall("rt_w_u64", 'v', "pl", tyg_addr_of(P, w), g.v); put_lit(intern_c(")"), w); return;
		case PR_OPAQUE: put_lit(intern_c(type_str(t)), w); return;
		}
		return;
	}
	if (op & PR_DEF) {
		/* the generated printer takes the value's address */
		tyg_addr a = g.a;
		if (!g.mem) { a = temp(t); store(a, g, t); }
		tyg_arg args[2]; memset(args, 0, sizeof args);
		args[0].val = tyg_addr_of(P, a); args[1].val = tyg_addr_of(P, w);
		tyg_call(P, dfsig, tyg_direct(dfsym[op & ~PR_DEF]), args, 2, NULL, NULL);
		return;
	}
	if (op == PR_NAME) {
		if (ty->kind != TY_UNION && ty->kind != TY_ERRSET) { put_lit(ty->name, w); return; }   /* an error or variant struct */
		tyg_val tag = tyg_load(P, TYG_I32, g.a, 0);
		tyg_block done = tyg_block_new(P);
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			i64 tv = ty->kind == TY_ERRSET ? types.v[f.type].tag : i;
			tyg_block yes = tyg_block_new(P), no = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, tv)), yes, no);
			tyg_block_set(P, yes);
			put_lit(f.name, w);
			tyg_jump(P, done);
			tyg_block_set(P, no);
		}
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return;
	}
	Sig *sg = &sigs.v[decls.v[op].aux];
	call_fmt(op, g, sparams.v[sg->pstart].type, w);
}

/* assert(cond) and assert(cond, msg): the parts check.c's assert_record lists are kept as the condition
   runs, and a failure writes each one that ran, a Str in quotes, below the message */
static __attribute__((noinline)) GV gen_assert(u32 n, u32 *A, u32 na, u32 tok) {
	u32 rec = node_aux[n] + 1 + na;
	StrId ctext = extra.v[rec];
	u32 nc = extra.v[rec + 1];
	u32 *part = xrealloc(NULL, (4 * nc + 1) * sizeof *part), *node = xrealloc(NULL, (nc + 1) * sizeof *node);
	memcpy(part, &extra.v[rec + 2], 4 * nc * sizeof *part);
	tyg_addr *slot = xrealloc(NULL, (nc + 1) * sizeof *slot);
	tyg_local *ran = xrealloc(NULL, (nc + 1) * sizeof *ran);
	for (u32 i = 0; i < nc; i++) {
		node[i] = part[4 * i];
		slot[i] = temp(node_type[node[i]]);
		ran[i] = tyg_local_new(P, 1, 1);
		tyg_store(P, TYG_I8, tyg_at_local(ran[i], 0), tyg_iconst(P, TYG_I8, 0), 0);
	}
	ACapGen c = {nc, node, slot, ran}, *outer = acap_cur;
	acap_cur = nc ? &c : NULL;
	tyg_val cv = gen_value(A[0]).v;
	acap_cur = outer;
	tyg_block good = tyg_block_new(P), bad = tyg_block_new(P);
	tyg_branch(P, cv, good, bad);
	tyg_block_set(P, bad);
	StrId ct = ctext != NONE ? ctext : intern_c("");
	if (nc == 0) {
		if (na == 2) {
			tyg_addr m = str_arg(A[1]);
			rtcall("rt_panic", 'n', "plpl", tyg_load(P, TYG_I64, m, 0), tyg_load(P, TYG_I64, addr_off(m, 8), 0), str_ptr(file_str(tok)), ic(line_of(tok)));
			tyg_unreachable(P);
		} else {
			char *buf = xrealloc(NULL, str_len(ct) + 32);
			sprintf(buf, "assertion failed: %s", str_of(ct));
			panic_at(tok, buf);
			free(buf);
		}
	} else {
		/* Writer.Buffer(String.with_cap(128)) */
		tyg_addr w = temp(pr_writer_type);
		u32 off = types.v[pr_writer_type].payload_off;
		tyg_store(P, TYG_I32, w, tyg_iconst(P, TYG_I32, 0), 0);
		tyg_store(P, TYG_I64, addr_off(w, off), rtcall("rt_alloc", 'p', "ll", ic(128), ic(1)), 0);
		tyg_store(P, TYG_I64, addr_off(w, off + 8), ic(0), 0);
		tyg_store(P, TYG_I64, addr_off(w, off + 16), ic(128), 0);
		if (na == 2) {
			tyg_addr m = str_arg(A[1]);
			rtcall("rt_w_bytes", 'v', "ppl", tyg_addr_of(P, w), tyg_load(P, TYG_I64, m, 0), tyg_load(P, TYG_I64, addr_off(m, 8), 0));
		} else { put_lit(intern_c("assertion failed: "), w); put_lit(ct, w); }
		for (u32 i = 0; i < nc; i++) {
			TypeId t = node_type[node[i]];
			u32 op = part[4 * i + 1];
			StrId text = part[4 * i + 3];
			tyg_block yes = tyg_block_new(P), no = tyg_block_new(P), next = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_NE, tyg_load(P, TYG_I8, tyg_at_local(ran[i], 0), 0), tyg_iconst(P, TYG_I8, 0)), yes, no);
			tyg_block_set(P, yes);
			put_lit(intern_c("\n  "), w); put_lit(text, w); put_lit(intern_c(" = "), w);
			/* a long value is cut at 200 bytes, so one big struct does not bury the rest */
			tyg_local start = tyg_local_new(P, 8, 8);
			tyg_store(P, TYG_I64, tyg_at_local(start, 0), tyg_load(P, TYG_I64, addr_off(w, off + 8), 0), 0);
			put_value(load(slot[i], t), t, op == (PR_BI | PR_STR) ? PR_BI | PR_QSTR : op, w);
			rtcall("rt_w_cap", 'v', "pll", tyg_addr_of(P, w), tyg_load(P, TYG_I64, tyg_at_local(start, 0), 0), ic(200));
			tyg_jump(P, next);
			tyg_block_set(P, no);
			if (part[4 * i + 2]) { put_lit(intern_c("\n  "), w); put_lit(text, w); put_lit(intern_c(": not evaluated"), w); }   /* an and/or skipped it */
			tyg_jump(P, next);
			tyg_block_set(P, next);
		}
		rtcall("rt_panic", 'n', "plpl", tyg_load(P, TYG_I64, addr_off(w, off), 0), tyg_load(P, TYG_I64, addr_off(w, off + 8), 0), str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_unreachable(P);
	}
	tyg_block_set(P, good);
	free(part); free(node); free(slot); free(ran);
	return gv_val(0);
}

/* print, println, eprintln, fmt and panic */
static GV gen_print(u32 n, int bi, u32 *A, u32 na, u32 tok) {
	u32 rec = node_aux[n];
	tyg_addr w = temp(pr_writer_type);
	u32 off = types.v[pr_writer_type].payload_off;
	if (bi == BI_FMT || bi == BI_PANIC) {
		/* Writer.Buffer(String.with_cap(64)) */
		tyg_store(P, TYG_I32, w, tyg_iconst(P, TYG_I32, 0), 0);
		tyg_store(P, TYG_I64, addr_off(w, off), rtcall("rt_alloc", 'p', "ll", ic(64), ic(1)), 0);
		tyg_store(P, TYG_I64, addr_off(w, off + 8), ic(0), 0);
		tyg_store(P, TYG_I64, addr_off(w, off + 16), ic(64), 0);
	} else tyg_store(P, TYG_I32, w, tyg_iconst(P, TYG_I32, bi == BI_EPRINTLN ? 2 : 1), 0);   /* Writer.Stdout, Writer.Stderr */
	/* every argument is evaluated before anything is written, so a panicking one leaves no half line;
	   a literal needs no temporary */
	tyg_addr held[32]; TypeId ht[32];
	for (u32 i = 0; i < na; i++) {
		if (NK(A[i]) == N_STR) continue;
		ht[i] = vtype(A[i]);
		held[i] = temp(ht[i]);
		store(held[i], gen_value(A[i]), ht[i]);
	}
	for (u32 i = 0; i < na; i++) {
		if (NK(A[i]) == N_STR) put_lit(NA(A[i]), w);
		else put_value(load(held[i], ht[i]), ht[i], extra.v[rec + 1 + na + i], w);
	}
	if (bi == BI_PRINTLN || bi == BI_EPRINTLN) put_lit(intern_c("\n"), w);
	if (bi == BI_FMT) return gv_mem(addr_off(w, off));
	if (bi == BI_PANIC) {
		rtcall("rt_panic", 'n', "plpl", tyg_load(P, TYG_I64, addr_off(w, off), 0), tyg_load(P, TYG_I64, addr_off(w, off + 8), 0), str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_unreachable(P);
		return gv_val(0);
	}
	rtcall("rt_out_end", 'v', "");
	return gv_val(0);
}

static const char *math_fn(int bi, int f32) {
	static const char *d[] = {"sqrt", "sin", "cos", "tan", "atan2", "floor", "ceil", "round", "pow", "exp", "log", "asin", "acos", "atan", "fmod", "log2", "hypot"};
	static const char *f[] = {"sqrtf", "sinf", "cosf", "tanf", "atan2f", "floorf", "ceilf", "roundf", "powf", "expf", "logf", "asinf", "acosf", "atanf", "fmodf", "log2f", "hypotf"};
	int i;
	switch (bi) {
	case BI_SQRT: i = 0; break; case BI_SIN: i = 1; break; case BI_COS: i = 2; break; case BI_TAN: i = 3; break;
	case BI_ATAN2: i = 4; break; case BI_FLOOR: i = 5; break; case BI_CEIL: i = 6; break; case BI_ROUND: i = 7; break;
	case BI_POW: i = 8; break; case BI_EXP: i = 9; break; case BI_LOG: i = 10; break; case BI_ASIN: i = 11; break;
	case BI_ACOS: i = 12; break; case BI_ATAN: i = 13; break; case BI_LOG2: i = 15; break; case BI_HYPOT: i = 16; break;
	default: i = 14; break;
	}
	return f32 ? f[i] : d[i];
}

/* a < b for sort: the block, or the natural order of numbers and Str */
static tyg_val sort_less(u32 blk, u32 cmp, TypeId et, tyg_val pa, tyg_val pb) {
	if (blk == NONE) {
		if (cmp != NONE) {
			/* the element type's op_cmp(a, b) < 0, each element copied in as a < b would */
			tyg_arg args[4]; int na = 0;
			push_arg(args, &na, hold(gv_mem(tyg_at_val(pa, 0)), et), et);
			push_arg(args, &na, hold(gv_mem(tyg_at_val(pb, 0)), et), et);
			tyg_val c = tyg_call(P, sig_of(decls.v[cmp].aux), tyg_direct(dsym[cmp]), args, na, NULL, NULL);
			return tyg_cmp(P, TYG_SLT, c, ic(0));
		}
		if (types.v[et].kind == TY_STR) {
			tyg_val c = rtcall("rt_str_cmp", 'l', "pp", pa, pb);
			return tyg_cmp(P, TYG_SLT, c, ic(0));
		}
		tyg_val a = tyg_load(P, sc(et), tyg_at_val(pa, 0), 0), b = tyg_load(P, sc(et), tyg_at_val(pb, 0), 0);
		return tyg_cmp(P, cmp_cond(T_LT, et), a, b);
	}
	BlockBind b; b.frame = cur_frame; b.bt = node_type[blk]; b.np = 2; b.drec = node_aux[blk];
	u32 rec = NA(blk); b.body = extra.v[rec + 1 + extra.v[rec]];
	Store vals[2];
	tyg_val ps[2] = {pa, pb};
	for (int i = 0; i < 2; i++) {
		tyg_local l = tyg_local_new(P, tsize(et) ? tsize(et) : 1, talign(et));
		if (tsize(et)) tyg_copy(P, tyg_at_local(l, 0), tyg_at_val(ps[i], 0), tsize(et));
		vals[i].kind = ST_LOCAL; vals[i].base = l;
	}
	return run_block(b, vals, 2).v;
}

/* heapsort in place: the build and extract phases share one sift loop */
static GV gen_sort(u32 call, u32 *A, u32 na, u32 tok) {
	(void)tok;
	TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
	TypeId et = types.v[ct].a;
	u32 es = tsize(et);
	u32 blk = na == 2 ? A[1] : NONE;
	u32 cmp = NONE;   /* the element type's op_cmp, found by the checker */
	if (blk == NONE) for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) if (sort_cmps.v[i] == call) { cmp = sort_cmps.v[i + 1]; break; }
	tyg_local hl = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(hl, 0), container_ptr(A[0]), 0);
	tyg_local startl = tyg_local_new(P, 8, 8), endl = tyg_local_new(P, 8, 8), rootl = tyg_local_new(P, 8, 8), childl = tyg_local_new(P, 8, 8);
	tyg_addr tmp = temp(et);
#define LD(l) tyg_load(P, TYG_I64, tyg_at_local(l, 0), 0)
#define ST(l, v) tyg_store(P, TYG_I64, tyg_at_local(l, 0), (v), 0)
#define ELEM(i) tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(LD(hl), 0), 0), tyg_bin(P, TYG_MUL, (i), ic(es)))
	tyg_val n = tyg_load(P, TYG_I64, tyg_at_val(LD(hl), 8), 0);
	ST(endl, n);
	ST(startl, tyg_bin(P, TYG_SDIV, n, ic(2)));
	tyg_block head = tyg_block_new(P), build = tyg_block_new(P), extract = tyg_block_new(P), sift = tyg_block_new(P), done = tyg_block_new(P);
	tyg_jump(P, head);
	tyg_block_set(P, head);
	tyg_branch(P, tyg_cmp(P, TYG_SGT, LD(startl), ic(0)), build, extract);
	tyg_block_set(P, build);
	ST(startl, tyg_bin(P, TYG_SUB, LD(startl), ic(1)));
	ST(rootl, LD(startl));
	tyg_jump(P, sift);
	tyg_block_set(P, extract);
	ST(endl, tyg_bin(P, TYG_SUB, LD(endl), ic(1)));
	tyg_block swap0 = tyg_block_new(P);
	tyg_branch(P, tyg_cmp(P, TYG_SLE, LD(endl), ic(0)), done, swap0);
	tyg_block_set(P, swap0);
	if (es) {
		tyg_copy(P, tmp, tyg_at_val(ELEM(ic(0)), 0), es);
		tyg_move(P, tyg_at_val(ELEM(ic(0)), 0), tyg_at_val(ELEM(LD(endl)), 0), es);
		tyg_copy(P, tyg_at_val(ELEM(LD(endl)), 0), tmp, es);
	}
	ST(rootl, ic(0));
	tyg_jump(P, sift);
	/* sift root down within [0, end) */
	tyg_block_set(P, sift);
	tyg_block s1 = tyg_block_new(P), s2 = tyg_block_new(P), s3 = tyg_block_new(P), s4 = tyg_block_new(P), s5 = tyg_block_new(P);
	ST(childl, tyg_bin(P, TYG_ADD, tyg_bin(P, TYG_MUL, LD(rootl), ic(2)), ic(1)));
	tyg_branch(P, tyg_cmp(P, TYG_SGE, LD(childl), LD(endl)), head, s1);
	tyg_block_set(P, s1);
	tyg_branch(P, tyg_cmp(P, TYG_SLT, tyg_bin(P, TYG_ADD, LD(childl), ic(1)), LD(endl)), s2, s3);
	tyg_block_set(P, s2);
	tyg_val lt = sort_less(blk, cmp, et, ELEM(LD(childl)), ELEM(tyg_bin(P, TYG_ADD, LD(childl), ic(1))));
	tyg_block s2b = tyg_block_new(P);
	tyg_branch(P, lt, s2b, s3);
	tyg_block_set(P, s2b);
	ST(childl, tyg_bin(P, TYG_ADD, LD(childl), ic(1)));
	tyg_jump(P, s3);
	tyg_block_set(P, s3);
	tyg_val lt2 = sort_less(blk, cmp, et, ELEM(LD(rootl)), ELEM(LD(childl)));
	tyg_branch(P, lt2, s4, s5);
	tyg_block_set(P, s4);
	if (es) {
		tyg_copy(P, tmp, tyg_at_val(ELEM(LD(rootl)), 0), es);
		tyg_move(P, tyg_at_val(ELEM(LD(rootl)), 0), tyg_at_val(ELEM(LD(childl)), 0), es);
		tyg_copy(P, tyg_at_val(ELEM(LD(childl)), 0), tmp, es);
	}
	ST(rootl, LD(childl));
	tyg_jump(P, sift);
	tyg_block_set(P, s5);
	tyg_jump(P, head);
	tyg_block_set(P, done);
#undef LD
#undef ST
#undef ELEM
	return gv_val(0);
}

static GV gen_builtin(u32 n, int bi) {
	u32 rec = node_aux[n];
	bnargs = extra.v[rec];
	for (u32 i = 0; i < bnargs && i < 32; i++) bargs[i] = extra.v[rec + 1 + i];
	u32 A[32]; u32 na = bnargs; memcpy(A, bargs, sizeof A);
	TypeId rt = node_type[n];
	u32 tok = NT(n);
	switch (bi) {
	case BI_PUSH: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		TypeId et = types.v[ct].kind == TY_ARRAY ? types.v[ct].a : T_U8_ID;
		GV v = gen_value(A[1]);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val len = hdr_field(h, 8), cap = hdr_field(h, 16);
		tyg_block full = tyg_block_new(P), ok = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SLT, len, cap), ok, full);
		tyg_block_set(P, full);
		rtcall("rt_panic_full", 'n', "ppl", cstr(type_str(ct)), str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_unreachable(P);
		tyg_block_set(P, ok);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		len = hdr_field(h, 8);
		u32 es = tsize(et);
		tyg_val ep = tyg_bin(P, TYG_ADD, hdr_field(h, 0), es == 1 ? len : tyg_bin(P, TYG_MUL, len, ic(es)));
		depth_check(v, et, DEST_ADDR, ep, tok);
		store(tyg_at_val(ep, 0), v, et);
		tyg_store(P, TYG_I64, tyg_at_val(h, 8), tyg_bin(P, TYG_ADD, len, ic(1)), 0);
		return gv_val(0);
	}
	case BI_POP: case BI_LAST: {
		tyg_val h = container_ptr(A[0]);
		TypeId et = types.v[rt].a;
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		tyg_val len = hdr_field(h, 8);
		tyg_block some = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SGT, len, ic(0)), some, done);
		tyg_block_set(P, some);
		tyg_val nl = tyg_bin(P, TYG_SUB, len, ic(1));
		u32 es = tsize(et);
		tyg_val ep = tyg_bin(P, TYG_ADD, hdr_field(h, 0), tyg_bin(P, TYG_MUL, nl, ic(es)));
		store_tag(r, 1);
		if (es) tyg_copy(P, addr_off(r, types.v[rt].payload_off), tyg_at_val(ep, 0), es);
		if (bi == BI_POP) tyg_store(P, TYG_I64, tyg_at_val(h, 8), nl, 0);
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return gv_mem(r);
	}
	case BI_LEN: case BI_CAP: {
		{
			TypeId ft = vtype(A[0]); if (types.v[ft].kind == TY_PTR) ft = types.v[ft].a;
			if (types.v[ft].kind == TY_FIXED) return gv_val(ic(types.v[ft].b));   /* a constant */
		}
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		if (types.v[ct].kind == TY_MAP) return gv_val(hdr_field(tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0), bi == BI_LEN ? 24 : 32));
		return gv_val(hdr_field(h, bi == BI_LEN ? 8 : 16));
	}
	case BI_CLEAR: {
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		if (types.v[ct].kind == TY_MAP) rtcall("rt_map_clear", 'v', "p", tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0));
		else tyg_store(P, TYG_I64, tyg_at_val(h, 8), ic(0), 0);
		return gv_val(0);
	}
	case BI_AT: case BI_AT_MUT: case BI_GET: {
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		if (types.v[ct].kind == TY_MAP) {
			TypeId vt = types.v[ct].b;
			tyg_addr k = to_mem(gen_value(A[1]), types.v[ct].a);
			tyg_val m = tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0), 0);
			tyg_val slot = rtcall("rt_map_find", 'l', "pp", m, tyg_addr_of(P, k));
			tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
			tyg_block yes = tyg_block_new(P), done = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_SGE, slot, ic(0)), yes, done);
			tyg_block_set(P, yes);
			m = tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0), 0);
			tyg_val vp = tyg_bin(P, TYG_ADD, hdr_field(m, 8), tyg_bin(P, TYG_MUL, slot, ic(tsize(vt))));
			store_tag(r, 1);
			if (tsize(vt)) tyg_copy(P, addr_off(r, types.v[rt].payload_off), tyg_at_val(vp, 0), tsize(vt));
			tyg_jump(P, done);
			tyg_block_set(P, done);
			return gv_mem(r);
		}
		tyg_val idx = gen_value(A[1]).v;
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		bounds(idx, hdr_field(h, 8), tok);
		TypeId et = types.v[ct].a;
		u32 es = tsize(et);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, hdr_field(h, 0), es == 1 ? idx : tyg_bin(P, TYG_MUL, idx, ic(es)));
		if (bi == BI_GET) return load(tyg_at_val(ep, 0), et);
		return gv_val(ep);
	}
	case BI_SWAP_REMOVE: case BI_REMOVE_AT: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		TypeId et = rt; u32 es = tsize(et);
		tyg_local il = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(il, 0), gen_value(A[1]).v, 0);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val idx = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
		tyg_val len = hdr_field(h, 8);
		bounds(idx, len, tok);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		idx = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
		len = hdr_field(h, 8);
		tyg_val base = hdr_field(h, 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, idx, ic(es)));
		tyg_addr r = temp(et);
		if (es) tyg_copy(P, r, tyg_at_val(ep, 0), es);
		tyg_val nl = tyg_bin(P, TYG_SUB, len, ic(1));
		if (bi == BI_SWAP_REMOVE) {
			tyg_val lp = tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, nl, ic(es)));
			if (es) tyg_move(P, tyg_at_val(ep, 0), tyg_at_val(lp, 0), es);
		} else {
			tyg_val next = tyg_bin(P, TYG_ADD, ep, ic(es));
			tyg_val cnt = tyg_bin(P, TYG_MUL, tyg_bin(P, TYG_SUB, nl, idx), ic(es));
			tyg_move_dyn(P, ep, next, cnt);
		}
		tyg_store(P, TYG_I64, tyg_at_val(h, 8), nl, 0);
		return load(r, et);
	}
	case BI_INSERT_AT: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		TypeId et = types.v[ct].a; u32 es = tsize(et);
		tyg_local il = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(il, 0), gen_value(A[1]).v, 0);
		GV v = gen_value(A[2]);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val idx = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
		tyg_val len = hdr_field(h, 8);
		bounds(idx, tyg_bin(P, TYG_ADD, len, ic(1)), tok);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		check_or_panic(tyg_cmp(P, TYG_SLT, hdr_field(h, 8), hdr_field(h, 16)), tok, "Array full");
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		idx = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
		len = hdr_field(h, 8);
		tyg_val ep = tyg_bin(P, TYG_ADD, hdr_field(h, 0), tyg_bin(P, TYG_MUL, idx, ic(es)));
		depth_check(v, et, DEST_ADDR, ep, tok);
		tyg_move_dyn(P, tyg_bin(P, TYG_ADD, ep, ic(es)), ep, tyg_bin(P, TYG_MUL, tyg_bin(P, TYG_SUB, len, idx), ic(es)));
		store(tyg_at_val(ep, 0), v, et);
		tyg_store(P, TYG_I64, tyg_at_val(h, 8), tyg_bin(P, TYG_ADD, len, ic(1)), 0);
		return gv_val(0);
	}
	case BI_RESIZE: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		u32 es = types.v[ct].kind == TY_ARRAY ? tsize(types.v[ct].a) : 1;
		tyg_local nl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(nl, 0), gen_value(A[1]).v, 0);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val nv = tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0);
		check_or_panic(tyg_cmp(P, TYG_ULE, nv, hdr_field(h, 16)), tok, "resize beyond the capacity");
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		nv = tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0);
		tyg_val len = hdr_field(h, 8);
		tyg_block grow = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SGT, nv, len), grow, done);
		tyg_block_set(P, grow);
		tyg_val start = tyg_bin(P, TYG_ADD, hdr_field(h, 0), tyg_bin(P, TYG_MUL, len, ic(es)));
		tyg_set_dyn(P, start, tyg_iconst(P, TYG_I8, 0), tyg_bin(P, TYG_MUL, tyg_bin(P, TYG_SUB, nv, len), ic(es)));
		tyg_jump(P, done);
		tyg_block_set(P, done);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_store(P, TYG_I64, tyg_at_val(h, 8), tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0), 0);
		return gv_val(0);
	}
	case BI_SLICE: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		int fixed = types.v[ct].kind == TY_FIXED;   /* [N]T: h is the address of the elements, the length is N */
		tyg_local fl = tyg_local_new(P, 8, 8), tl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(fl, 0), gen_value(A[1]).v, 0);
		tyg_store(P, TYG_I64, tyg_at_local(tl, 0), gen_value(A[2]).v, 0);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val from = tyg_load(P, TYG_I64, tyg_at_local(fl, 0), 0), to = tyg_load(P, TYG_I64, tyg_at_local(tl, 0), 0);
		tyg_val ok1 = tyg_cmp(P, TYG_ULE, from, to);
		tyg_val ok2 = tyg_cmp(P, TYG_ULE, to, fixed ? ic(types.v[ct].b) : hdr_field(h, 8));
		check_or_panic(tyg_bin(P, TYG_AND, ok1, ok2), tok, "slice out of range");
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		from = tyg_load(P, TYG_I64, tyg_at_local(fl, 0), 0); to = tyg_load(P, TYG_I64, tyg_at_local(tl, 0), 0);
		u32 es = types.v[ct].kind == TY_ARRAY || types.v[ct].kind == TY_SLICE || fixed ? tsize(types.v[ct].a) : 1;
		tyg_addr r = temp(rt);
		tyg_store(P, TYG_I64, r, tyg_bin(P, TYG_ADD, fixed ? h : hdr_field(h, 0), tyg_bin(P, TYG_MUL, from, ic(es))), 0);
		tyg_val nlen = tyg_bin(P, TYG_SUB, to, from);
		tyg_store(P, TYG_I64, addr_off(r, 8), nlen, 0);
		return gv_mem(r);
	}
	case BI_PUT: case BI_HAS: case BI_REMOVE: case BI_GET_PTR: {
		tyg_val h = container_ptr(A[0]);
		tyg_local ml = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(ml, 0), tyg_load(P, TYG_I64, tyg_at_val(h, 0), 0), 0);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		TypeId kt = types.v[ct].a, vt = types.v[ct].b;
		tyg_addr k = to_mem(gen_value(A[1]), kt);
		if (bi == BI_HAS) {
			tyg_val slot = rtcall("rt_map_find", 'l', "pp", tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), tyg_addr_of(P, k));
			return gv_val(tyg_cmp(P, TYG_SGE, slot, ic(0)));
		}
		if (bi == BI_PUT) {
			GV v = gen_value(A[2]);
			tyg_addr vm = to_mem(v, vt);
			{
				/* key and value are stored in the map's buffers: the map's own depth */
				tyg_val md = tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0);
				depth_check(gv_mem(k), kt, DEST_ADDR, md, tok);
				depth_check(gv_mem(vm), vt, DEST_ADDR, md, tok);
			}
			tyg_local fresh = tyg_local_new(P, 8, 8);
			tyg_val slot = rtcall("rt_map_insert", 'l', "ppppl", tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), tyg_addr_of(P, k),
				tyg_addr_of(P, tyg_at_local(fresh, 0)), str_ptr(file_str(tok)), ic(line_of(tok)));
			tyg_local sl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(sl, 0), slot, 0);
			tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
			tyg_val m = tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0);
			tyg_val vp = tyg_bin(P, TYG_ADD, hdr_field(m, 8), tyg_bin(P, TYG_MUL, tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0), ic(tsize(vt))));
			tyg_local vpl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(vpl, 0), vp, 0);
			tyg_block old = tyg_block_new(P), wr = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_EQ, tyg_load(P, TYG_I64, tyg_at_local(fresh, 0), 0), ic(0)), old, wr);
			tyg_block_set(P, old);
			store_tag(r, 1);
			if (tsize(vt)) tyg_copy(P, addr_off(r, types.v[rt].payload_off), tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(vpl, 0), 0), 0), tsize(vt));
			tyg_jump(P, wr);
			tyg_block_set(P, wr);
			if (tsize(vt)) tyg_copy(P, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(vpl, 0), 0), 0), vm, tsize(vt));
			return gv_mem(r);
		}
		tyg_val slot = rtcall(bi == BI_REMOVE ? "rt_map_remove" : "rt_map_find", 'l', "pp", tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0), tyg_addr_of(P, k));
		tyg_local sl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(sl, 0), slot, 0);
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		tyg_block yes = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SGE, slot, ic(0)), yes, done);
		tyg_block_set(P, yes);
		tyg_val m = tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0);
		tyg_val vp = tyg_bin(P, TYG_ADD, hdr_field(m, 8), tyg_bin(P, TYG_MUL, tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0), ic(tsize(vt))));
		store_tag(r, 1);
		if (bi == BI_GET_PTR) tyg_store(P, TYG_I64, addr_off(r, types.v[rt].payload_off), vp, 0);
		else if (tsize(vt)) tyg_copy(P, addr_off(r, types.v[rt].payload_off), tyg_at_val(vp, 0), tsize(vt));
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return gv_mem(r);
	}
	case BI_EQ: case BI_STARTS_WITH: case BI_ENDS_WITH: case BI_FIND: {
		tyg_addr a = str_arg(A[0]);
		tyg_local al = tyg_local_new(P, 16, 8); tyg_copy(P, tyg_at_local(al, 0), a, 16);
		tyg_addr b = str_arg(A[1]);
		tyg_val ap = tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), an = tyg_load(P, TYG_I64, tyg_at_local(al, 8), 0);
		tyg_val bp = tyg_load(P, TYG_I64, b, 0), bn = tyg_load(P, TYG_I64, addr_off(b, 8), 0);
		if (bi == BI_EQ) return gv_val(tyg_convert(P, TYG_TRUNC, TYG_I8, rtcall("rt_str_eq", 'l', "plpl", ap, an, bp, bn)));
		if (bi == BI_FIND) {
			tyg_val pos = rtcall("rt_str_find", 'l', "plpl", ap, an, bp, bn);
			tyg_local pl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(pl, 0), pos, 0);
			tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
			tyg_block yes = tyg_block_new(P), done = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_SGE, pos, ic(0)), yes, done);
			tyg_block_set(P, yes);
			store_tag(r, 1);
			tyg_store(P, TYG_I64, addr_off(r, types.v[rt].payload_off), tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0);
			tyg_jump(P, done);
			tyg_block_set(P, done);
			return gv_mem(r);
		}
		/* starts_with / ends_with: compare the prefix or suffix of a */
		tyg_local res = tyg_local_new(P, 1, 1);
		tyg_store(P, TYG_I8, tyg_at_local(res, 0), tyg_iconst(P, TYG_I8, 0), 0);
		tyg_block cmpb = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_SGE, an, bn), cmpb, done);
		tyg_block_set(P, cmpb);
		tyg_val start = bi == BI_STARTS_WITH ? ap : tyg_bin(P, TYG_ADD, ap, tyg_bin(P, TYG_SUB, an, bn));
		tyg_val e = rtcall("rt_str_eq", 'l', "plpl", start, bn, bp, bn);
		tyg_store(P, TYG_I8, tyg_at_local(res, 0), tyg_convert(P, TYG_TRUNC, TYG_I8, e), 0);
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return gv_val(tyg_load(P, TYG_I8, tyg_at_local(res, 0), 0));
	}
	case BI_PUSH_STR: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(hl, 0), h, 0);
		tyg_addr s = str_arg(A[1]);
		tyg_local sl = tyg_local_new(P, 16, 8); tyg_copy(P, tyg_at_local(sl, 0), s, 16);
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val sn = tyg_load(P, TYG_I64, tyg_at_local(sl, 8), 0);
		tyg_val len = hdr_field(h, 8);
		check_or_panic(tyg_cmp(P, TYG_SLE, tyg_bin(P, TYG_ADD, len, sn), hdr_field(h, 16)), tok, "String full");
		h = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		len = hdr_field(h, 8);
		sn = tyg_load(P, TYG_I64, tyg_at_local(sl, 8), 0);
		tyg_copy_dyn(P, tyg_bin(P, TYG_ADD, hdr_field(h, 0), len), tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0), sn);
		tyg_store(P, TYG_I64, tyg_at_val(h, 8), tyg_bin(P, TYG_ADD, len, sn), 0);
		return gv_val(0);
	}
	case BI_AS_STR: {
		tyg_val h = container_ptr(A[0]);
		tyg_addr r = temp(T_STR_ID);
		tyg_copy(P, r, tyg_at_val(h, 0), 16);
		return gv_mem(r);
	}
	case BI_STR_AS_BYTES: {
		/* a Str and a Slice are both { ptr, len }: the header is the slice */
		return gv_mem(str_arg(A[0]));
	}
	case BI_PARSE_INT: case BI_PARSE_FLOAT: {
		tyg_addr s = str_arg(A[0]);
		tyg_local out = tyg_local_new(P, 8, 8);
		tyg_val ok = rtcall(bi == BI_PARSE_INT ? "rt_parse_int" : "rt_parse_float", 'l', "plp", tyg_load(P, TYG_I64, s, 0), tyg_load(P, TYG_I64, addr_off(s, 8), 0), tyg_addr_of(P, tyg_at_local(out, 0)));
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		tyg_block yes = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_NE, ok, ic(0)), yes, done);
		tyg_block_set(P, yes);
		store_tag(r, 1);
		tyg_copy(P, addr_off(r, types.v[rt].payload_off), tyg_at_local(out, 0), 8);
		tyg_jump(P, done);
		tyg_block_set(P, done);
		return gv_mem(r);
	}
	case BI_TRIM: {
		tyg_addr s = str_arg(A[0]);
		tyg_addr r = temp(T_STR_ID);
		tyg_copy(P, r, s, 16);
		tyg_val rp = tyg_addr_of(P, r);
		rtcall("rt_str_trim", 'v', "p", rp);
		return gv_mem(r);
	}
	case BI_PRINT: case BI_PRINTLN: case BI_EPRINTLN: case BI_FMT: case BI_PANIC: return gen_print(n, bi, A, na, tok);
	case BI_WRITE: {
		tyg_val wp = gen_ptr_arg(A[0]);
		tyg_local wl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(wl, 0), wp, 0);
		TypeId t = vtype(A[1]);
		tyg_addr h = temp(t); store(h, gen_value(A[1]), t);
		put_value(load(h, t), t, extra.v[node_aux[n] + 1 + 2 + 1], tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(wl, 0), 0), 0));
		return gv_val(0);
	}
	case BI_ASSERT: return gen_assert(n, A, na, tok);
	case BI_CLONE: {
		GV v = gen_value(A[0]);
		TypeId t = vtype(A[0]);
		if (types.v[t].kind == TY_MAP) {
			tyg_local ml = tyg_local_new(P, 8, 8);
			tyg_store(P, TYG_I64, tyg_at_local(ml, 0), v.v, 0);
			rtcall("rt_deep_copy", 'v', "ppl", tyg_addr_of(P, tyg_at_local(ml, 0)), deep_table(t), ic(deep_root(t)));
			return gv_val(tyg_load(P, TYG_I64, tyg_at_local(ml, 0), 0));
		}
		if (is_scalar(t)) return v;
		if (types.v[t].kind == TY_SLICE) {
			/* the copy of a view is an Array of its own: len = cap = the view's length */
			tyg_addr r = temp(rt);
			tyg_copy(P, r, v.a, 16);
			tyg_store(P, TYG_I64, addr_off(r, 16), tyg_load(P, TYG_I64, addr_off(r, 8), 0), 0);
			rtcall("rt_deep_copy", 'v', "ppl", tyg_addr_of(P, r), deep_table(rt), ic(deep_root(rt)));
			return gv_mem(r);
		}
		tyg_addr r = temp(rt);
		tyg_copy(P, r, v.a, tsize(t) < tsize(rt) ? tsize(t) : tsize(rt));
		if (deep_needed(t)) rtcall("rt_deep_copy", 'v', "ppl", tyg_addr_of(P, r), deep_table(t), ic(deep_root(t)));
		return gv_mem(r);
	}
	case BI_FORGET: gen_value(A[0]); return gv_val(0);
	case BI_SOME: {
		GV v = gen_value(A[0]);
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		store_tag(r, 1);
		store(addr_off(r, types.v[rt].payload_off), v, types.v[rt].a);
		return gv_mem(r);
	}
	case BI_OK: case BI_ERR: {
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		store_tag(r, bi == BI_OK ? 0 : 1);
		if (na == 1) {
			TypeId pt = bi == BI_OK ? types.v[rt].a : types.v[rt].b;
			GV v = gen_value(A[0]);
			if (tsize(pt)) store(addr_off(r, types.v[rt].payload_off), v, pt);
		}
		return gv_mem(r);
	}
	case BI_REPLACE: case BI_TAKE: {
		tyg_val p = gen_value(A[0]).v;
		tyg_local pl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(pl, 0), p, 0);
		tyg_addr r = temp(rt);
		tyg_copy(P, r, tyg_at_val(p, 0), tsize(rt));
		if (bi == BI_TAKE) tyg_zero(P, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0), tsize(rt));
		else {
			GV v = gen_value(A[1]);
			depth_check(v, rt, DEST_ADDR, tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), tok);
			store(tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0), v, rt);
		}
		return load(r, rt);
	}
	case BI_WITH_CAP: case BI_WITH_LEN: {
		/* Array(T).with_cap(n), .with_len(n), Map(K, V).with_cap(n), String.with_cap(n) */
		int has_len = bi == BI_WITH_LEN;
		tyg_val cap = gen_value(A[0]).v;
		tyg_local cl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(cl, 0), cap, 0);
		check_or_panic(tyg_cmp(P, TYG_SGE, cap, ic(0)), NT(n), "negative capacity");
		TypeId t = rt;
		if (types.v[t].kind == TY_MAP) {
			TypeId k = types.v[t].a, v = types.v[t].b;
			int kstr = types.v[k].kind == TY_STR || types.v[k].kind == TY_STRING;
			return gv_val(rtcall("rt_map_new", 'p', "llll", tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0), ic(tsize(k)), ic(tsize(v)), ic(kstr)));
		}
		TypeId et = types.v[t].kind == TY_ARRAY ? types.v[t].a : T_U8_ID;
		u32 es = tsize(et);
		tyg_val c = tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0);
		tyg_val p = rtcall("rt_alloc", 'p', "ll", es == 1 ? c : tyg_bin(P, TYG_MUL, c, ic(es)), ic(talign(et)));
		tyg_addr a = temp(t);
		tyg_store(P, TYG_I64, a, p, 0);
		tyg_store(P, TYG_I64, addr_off(a, 8), has_len ? c : ic(0), 0);
		tyg_store(P, TYG_I64, addr_off(a, 16), c, 0);
		return gv_mem(a);
	}
	case BI_POOL_MAKE: {
		/* Pool(T).make(n): the header, and the three tables in the current arena */
		TypeId et = types.v[rt].a;
		tyg_val cap = gen_value(A[0]).v;
		tyg_local cl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(cl, 0), cap, 0);
		check_or_panic(tyg_cmp(P, TYG_SGE, cap, ic(0)), tok, "negative capacity");
		tyg_addr a = temp(rt);
		rtcall("rt_pool_init", 'v', "plllpl", tyg_addr_of(P, a), tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0), ic(tsize(et)), ic(talign(et)), str_ptr(file_str(tok)), ic(line_of(tok)));
		return gv_mem(a);
	}
	case BI_POOL_INSERT: {
		tyg_local hl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(hl, 0), container_ptr(A[0]), 0);
		TypeId et = types.v[rt].a;
		GV v = gen_value(A[1]);
		tyg_val hp = tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0);
		tyg_val handle = rtcall("rt_pool_take", 'l', "ppl", hp, str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_local hd = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(hd, 0), handle, 0);
		tyg_val idx = tyg_bin(P, TYG_AND, tyg_load(P, TYG_I64, tyg_at_local(hd, 0), 0), ic(0xffffffff));
		tyg_val base = hdr_field(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0);
		tyg_val ep = tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, idx, ic(tsize(et))));
		depth_check(v, et, DEST_ADDR, ep, tok);
		store(tyg_at_val(ep, 0), v, et);
		return gv_val(tyg_load(P, TYG_I64, tyg_at_local(hd, 0), 0));
	}
	case BI_POOL_REMOVE: {
		/* the element comes back, the slot's generation moves on */
		tyg_local hl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(hl, 0), container_ptr(A[0]), 0);
		TypeId et = rt;
		tyg_val hv = gen_value(A[1]).v;
		tyg_val idx = rtcall("rt_pool_slot", 'l', "plpl", tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), hv, str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_local il = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(il, 0), idx, 0);
		tyg_addr r = temp(et);
		tyg_val base = hdr_field(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0);
		if (tsize(et)) tyg_copy(P, r, tyg_at_val(tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(tsize(et)))), 0), tsize(et));
		rtcall("rt_pool_release", 'v', "pl", tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0));
		return load(r, et);
	}
	case BI_POOL_HAS: {
		tyg_local hl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(hl, 0), container_ptr(A[0]), 0);
		tyg_val hv = gen_value(A[1]).v;
		return gv_val(tyg_convert(P, TYG_TRUNC, TYG_I8, rtcall("rt_pool_has", 'l', "pl", tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), hv)));
	}
	case BI_POOL_LEN: case BI_POOL_CAP: return gv_val(hdr_field(container_ptr(A[0]), bi == BI_POOL_LEN ? 24 : 32));
	case BI_POOL_CLEAR: rtcall("rt_pool_clear", 'v', "p", container_ptr(A[0])); return gv_val(0);
	case BI_POOL_SLOT: return gv_val(tyg_bin(P, TYG_AND, gen_value(A[0]).v, ic(0xffffffff)));
	case BI_POOL_EQ: {
		tyg_val a = gen_value(A[0]).v;
		tyg_local al = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(al, 0), a, 0);
		tyg_val b = gen_value(A[1]).v;
		return gv_val(tyg_cmp(P, TYG_EQ, tyg_load(P, TYG_I64, tyg_at_local(al, 0), 0), b));
	}
	case BI_POOL_INDEX: case BI_POOL_INDEX_MUT: {
		/* p[h]: where the live slot is; a stale handle panics */
		tyg_local hl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(hl, 0), container_ptr(A[0]), 0);
		TypeId et = types.v[rt].a;
		tyg_val hv = gen_value(A[1]).v;
		tyg_val idx = rtcall("rt_pool_slot", 'l', "plpl", tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), hv, str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_val base = hdr_field(tyg_load(P, TYG_I64, tyg_at_local(hl, 0), 0), 0);
		return gv_val(tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, idx, ic(tsize(et)))));
	}
	case BI_SIZE: {
		/* len times the element's size */
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (types.v[ct].kind == TY_PTR) ct = types.v[ct].a;
		u32 es = tsize(types.v[ct].a);
		tyg_val n = hdr_field(h, 8);
		return gv_val(es == 1 ? n : tyg_bin(P, TYG_MUL, n, ic(es)));
	}
	case BI_PTR: case BI_AS_BYTES: case BI_AS_BYTES_MUT: {
		/* the first word of the header: the buffer's address */
		tyg_val h = hdr_addr(A[0]);
		return gv_val(hdr_field(h, 0));
	}
	case BI_FROM_PTR: {
		/* Str { p, n } or Array { p, n, n } over memory that is not copied */
		tyg_val p = gen_ptr_arg(A[0]);
		tyg_local pl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(pl, 0), p, 0);
		tyg_val nv = gen_value(A[1]).v;
		tyg_addr a = temp(rt);
		tyg_store(P, TYG_I64, a, tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0);
		tyg_store(P, TYG_I64, addr_off(a, 8), nv, 0);
		if (types.v[rt].kind == TY_ARRAY) tyg_store(P, TYG_I64, addr_off(a, 16), nv, 0);
		return gv_mem(a);
	}
	case BI_MEM_AT: {
		tyg_val p = gen_value(A[0]).v;
		tyg_local pl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(pl, 0), p, 0);
		tyg_val i = gen_value(A[1]).v;
		u32 es = tsize(types.v[vtype(A[0])].a);
		p = tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0);
		return gv_val(es ? tyg_bin(P, TYG_ADD, p, es == 1 ? i : tyg_bin(P, TYG_MUL, i, ic(es))) : p);
	}
	case BI_MEM_ALLOC: case BI_MEM_ALLOC_ZEROED: {
		/* the arena hands out zeroed memory, so alloc and alloc_zeroed are the same call */
		TypeId et = types.v[rt].a;
		u32 es = tsize(et);
		tyg_val c = gen_value(A[0]).v;
		tyg_local cl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(cl, 0), c, 0);
		check_or_panic(tyg_cmp(P, TYG_SGE, c, ic(0)), tok, "negative size");
		c = tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0);
		return gv_val(rtcall("rt_alloc", 'p', "ll", es == 1 ? c : tyg_bin(P, TYG_MUL, c, ic(es)), ic(talign(et))));
	}
	case BI_MEM_WRITE: {
		TypeId et = types.v[vtype(A[0])].a;
		tyg_val p = gen_value(A[0]).v;
		tyg_local pl = tyg_local_new(P, 8, 8); tyg_store(P, TYG_I64, tyg_at_local(pl, 0), p, 0);
		GV v = gen_value(A[1]);
		depth_check(v, et, DEST_ADDR, tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), tok);
		store(tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(pl, 0), 0), 0), v, et);
		return gv_val(0);
	}
	case BI_MEM_COPY: {
		u32 es = tsize(types.v[vtype(A[0])].a);
		tyg_local dl = tyg_local_new(P, 8, 8), sl = tyg_local_new(P, 8, 8), nl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(dl, 0), gen_value(A[0]).v, 0);
		tyg_store(P, TYG_I64, tyg_at_local(sl, 0), gen_value(A[1]).v, 0);
		tyg_val n = gen_value(A[2]).v;
		tyg_store(P, TYG_I64, tyg_at_local(nl, 0), n, 0);
		check_or_panic(tyg_cmp(P, TYG_SGE, n, ic(0)), tok, "negative length");
		n = tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0);
		if (es) tyg_move_dyn(P, tyg_load(P, TYG_I64, tyg_at_local(dl, 0), 0), tyg_load(P, TYG_I64, tyg_at_local(sl, 0), 0), es == 1 ? n : tyg_bin(P, TYG_MUL, n, ic(es)));
		return gv_val(0);
	}
	case BI_THREAD_SPAWN: {
		/* the record: the runtime's 64 bytes, the *fn, the argument, room for the result; the thunk moves them */
		TypeId ft = node_type[A[0]];
		TypeId pt = tfields.v[types.v[ft].fields].type, R = types.v[ft].b;
		u32 roff = thr_roff(pt);
		tyg_local rl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(rl, 0), rtcall("rt_alloc", 'p', "ll", ic(roff + tsize(R)), ic(16)), 0);
		tyg_store(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), THR_FN), gen_value(A[0]).v, 0);
		GV v = types.v[pt].kind == TY_PTR ? gv_val(gen_ptr_arg(A[1])) : gen_value(A[1]);
		if (terminated()) return gv_val(0);
		store(tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), THR_ARG), v, pt);
		trace_line(tok);   /* under wasm the thread runs inside this call */
		rtcall("rt_spawn", 'v', "pplppl", tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), tyg_addr_of(P, tyg_at_sym(thsym[spawn_index(ft)], 0)),
			ic(roff), reloc_table(R), str_ptr(file_str(tok)), ic(line_of(tok)));
		return gv_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0));
	}
	case BI_THREAD_JOIN: {
		tyg_val h = gen_value(A[0]).v;
		tyg_val rp = rtcall("rt_join", 'p', "ppl", h, str_ptr(file_str(tok)), ic(line_of(tok)));
		if (rt == T_NEVER_ID) { tyg_unreachable(P); return gv_val(0); }
		if (rt == T_NOTHING_ID || !tsize(rt)) return gv_val(0);
		if (is_scalar(rt)) return gv_val(tyg_load(P, sc(rt), tyg_at_val(rp, 0), 0));
		tyg_addr r = temp(rt);
		tyg_copy(P, r, tyg_at_val(rp, 0), tsize(rt));
		return gv_mem(r);
	}
	case BI_CHAN_MAKE: {
		TypeId mt = types.v[rt].a;
		tyg_local cl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(cl, 0), gen_value(A[0]).v, 0);
		tyg_val bytes = gen_value(A[1]).v;
		return gv_val(rtcall("rt_chan_make", 'p', "lllppl", tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0), ic(tsize(mt)), bytes, reloc_table(mt),
			str_ptr(file_str(tok)), ic(line_of(tok))));
	}
	case BI_CHAN_SEND: {
		TypeId mt = types.v[vtype(A[0])].a;
		tyg_local cl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(cl, 0), gen_value(A[0]).v, 0);
		GV v = gen_value(A[1]);
		if (terminated()) return gv_val(0);
		tyg_addr m = tsize(mt) ? to_mem(v, mt) : temp(mt);
		rtcall("rt_chan_send", 'v', "pppl", tyg_load(P, TYG_I64, tyg_at_local(cl, 0), 0), tyg_addr_of(P, m), str_ptr(file_str(tok)), ic(line_of(tok)));
		return gv_val(0);
	}
	case BI_CHAN_RECV: case BI_CHAN_TRY_RECV: {
		/* ?T: the tag says whether the runtime wrote a message into the payload */
		tyg_val ch = gen_value(A[0]).v;
		tyg_addr r = temp(rt); tyg_zero(P, r, tsize(rt));
		tyg_val ok = rtcall("rt_chan_recv", 'l', "pplpl", ch, tyg_addr_of(P, addr_off(r, types.v[rt].payload_off)), ic(bi == BI_CHAN_RECV),
			str_ptr(file_str(tok)), ic(line_of(tok)));
		tyg_store(P, TYG_I32, r, tyg_convert(P, TYG_TRUNC, TYG_I32, ok), 0);
		return gv_mem(r);
	}
	case BI_CHAN_CLOSE: rtcall("rt_chan_close", 'v', "ppl", gen_value(A[0]).v, str_ptr(file_str(tok)), ic(line_of(tok))); return gv_val(0);
	case BI_CHAN_LEN: return gv_val(rtcall("rt_chan_len", 'l', "p", gen_value(A[0]).v));
	case BI_WEB_RUN:
		trace_line(tok);   /* the frames run inside this call */
		rtcall("rt_web_run", 'v', "ppl", gen_value(A[1]).v, gen_value(A[0]).v, ic(tsize(types.v[node_type[A[0]]].a)));
		return gv_val(0);
	case BI_MEM_IS_NULL: {
		tyg_val p = gen_value(A[0]).v;
		return gv_val(tyg_cmp(P, TYG_EQ, p, ic(0)));
	}
	case BI_MEM_USED: return gv_val(rtcall("rt_mem_used", 'l', ""));
	case BI_MEM_PEAK: return gv_val(rtcall("rt_mem_peak", 'l', ""));
	case BI_MEM_ALLOCS: return gv_val(rtcall("rt_mem_allocs", 'l', ""));
	case BI_MEM_DEPTH_OF: return gv_val(rtcall("rt_mem_depth_of", 'l', "p", gen_value(A[0]).v));
	case BI_MEM_DEPTH: return gv_val(rtcall("rt_mem_depth", 'l', ""));
	case BI_BUILD_FLAG: return gv_val(tyg_iconst(P, TYG_I8, build_flag_call(n)));
	case BI_MOVE_OUT: {
		tyg_val p = gen_value(A[0]).v;
		tyg_addr r = temp(rt);
		if (tsize(rt)) tyg_copy(P, r, tyg_at_val(p, 0), tsize(rt));
		return load(r, rt);
	}
	case BI_WRAPPING_ADD: case BI_WRAPPING_SUB: case BI_WRAPPING_MUL: {
		tyg_val a = gen_value(A[0]).v, b = gen_value(A[1]).v;
		wrapping_now = 1;
		tyg_val r = arith(bi == BI_WRAPPING_ADD ? T_PLUS : bi == BI_WRAPPING_SUB ? T_MINUS : T_STAR, a, b, rt);
		wrapping_now = 0;
		return gv_val(r);
	}
	case BI_POPCOUNT: case BI_CTZ: case BI_CLZ: {
		TypeId at = vtype(A[0]);
		tyg_val c = tyg_intrin(P, bi == BI_POPCOUNT ? TYG_POPCOUNT : bi == BI_CTZ ? TYG_CTZ : TYG_CLZ, gen_value(A[0]).v);
		return gv_val(tsize(at) < 8 ? tyg_convert(P, TYG_ZEXT, TYG_I64, c) : c);
	}
	case BI_MIN: case BI_MAX: {
		tyg_val a = gen_value(A[0]).v, b = gen_value(A[1]).v;
		tyg_val c = tyg_cmp(P, cmp_cond(T_LT, rt), a, b);
		return gv_val(bi == BI_MIN ? tyg_select(P, c, a, b) : tyg_select(P, c, b, a));
	}
	case BI_ABS: {
		tyg_val a = gen_value(A[0]).v;
		if (!type_is_signed(rt)) return gv_val(a);
		int f = type_is_float(rt);
		tyg_val neg = tyg_un(P, f ? TYG_FNEG : TYG_NEG, a);
		tyg_val c = tyg_cmp(P, f ? TYG_FLT : TYG_SLT, a, f ? tyg_fconst(P, sc(rt), 0) : tyg_iconst(P, sc(rt), 0));
		return gv_val(tyg_select(P, c, neg, a));
	}
	case BI_CLAMP: {
		tyg_val x = gen_value(A[0]).v, lo = gen_value(A[1]).v, hi = gen_value(A[2]).v;
		tyg_val c1 = tyg_cmp(P, cmp_cond(T_LT, rt), x, lo);
		tyg_val y = tyg_select(P, c1, lo, x);
		tyg_val c2 = tyg_cmp(P, cmp_cond(T_GT, rt), y, hi);
		return gv_val(tyg_select(P, c2, hi, y));
	}
	case BI_SORT: case BI_SORT_BY: return gen_sort(n, A, na, tok);
	default:
		if (bi >= BI_SQRT && bi <= BI_FMOD) {
			int f32 = sc(rt) == TYG_F32;
			const char *fn = math_fn(bi, f32);
			char k = f32 ? 'f' : 'd';
			if (na == 2) {
				char kinds[3] = {k, k, 0};
				tyg_val a = gen_value(A[0]).v, b = gen_value(A[1]).v;
				return gv_val(rtcall(fn, k, kinds, a, b));
			}
			char kinds[2] = {k, 0};
			return gv_val(rtcall(fn, k, kinds, gen_value(A[0]).v));
		}
	}
	fprintf(stderr, "internal: builtin %s not generated\n", bi_names[bi]);
	abort();
}

/* ======================================================================
 * Functions and the program
 * ====================================================================== */

static void gen_fn(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	P = tyg_proc_begin(M, dsym[d], sig_of(decls.v[d].aux));
	loc_info.n = 0;
	frames.n = 0; gloops.n = 0; cur_arena = 0; trace_in_fn = 0;
	trace_mod = toks.v[decls.v[d].tok].mod; inline_depth = 0;
	Frame f; memset(&f, 0, sizeof f); f.ret = s->ret;
	vpush(frames, f); cur_frame = 0;
	u32 tok = decls.v[d].tok;
	u32 line, col; tok_pos(tok, &line, &col);
	tyg_loc(P, mod_file[toks.v[tok].mod], (int)line, (int)col);
	trace_enter(d);
	int pi = 0;
	for (u32 i = 0; i < s->np; i++) {
		SigParam *sp = &sparams.v[s->pstart + i];
		if (types.v[sp->type].kind == TY_BLOCK) continue;
		tyg_val v = tyg_param(P, pi++);
		if (is_scalar(sp->type)) {
			tyg_local l = tyg_local_new(P, tsize(sp->type), talign(sp->type));
			tyg_store(P, sc(sp->type), tyg_at_local(l, 0), v, 0);
			dstore[sp->decl].kind = ST_LOCAL; dstore[sp->decl].base = l;
		} else {
			tyg_local l = tyg_local_new(P, 8, 8);
			tyg_store(P, TYG_I64, tyg_at_local(l, 0), v, 0);
			/* the param is an address the procedure may write; keep it in a local so it survives */
			dstore[sp->decl].kind = ST_VAL; dstore[sp->decl].base = (i32)tyg_load(P, TYG_I64, tyg_at_local(l, 0), 0);
		}
	}
	frame_top_begin();
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	gen_block(body);
	if (!terminated()) {
		if (s->ret == T_NOTHING_ID) { trace_pop(); tyg_ret(P, 0); }
		else if (types.v[s->ret].kind == TY_RESULT && types.v[s->ret].a == T_NOTHING_ID) {   /* the end of Nothing or E is ok() */
			tyg_addr r = temp(s->ret); tyg_zero(P, r, tsize(s->ret));
			trace_pop();
			if (is_scalar(s->ret)) tyg_ret(P, tyg_load(P, sc(s->ret), r, 0));
			else tyg_ret_mem(P, r);
		} else tyg_unreachable(P);
	}
	trace_in_fn = 0;
	frame_top_end();
	if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in %s)\n", tyg_error(M), str_of(decls.v[d].name)); exit(1); }
}

/* the thread entry for a *fn type, pt_fn<type>(rec): the runtime calls it on the new thread with the record
   spawn filled. It reads the *fn at THR_FN and the argument at THR_ARG, calls through the pointer, and
   leaves the result at thr_roff. */
static void gen_thunk(u32 k) {
	TypeId ft = spawn_types.v[k];
	TypeId pt = tfields.v[types.v[ft].fields].type, R = types.v[ft].b;
	const tyg_type *ps[1] = { tyg_type_ptr(M) };
	P = tyg_proc_begin(M, thsym[k], tyg_sig_new(M, tyg_type_scalar(M, TYG_VOID), ps, 1, 0));
	tyg_loc(P, mod_file[0], 1, 1);
	tyg_local rl = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(rl, 0), tyg_param(P, 0), 0);
	tyg_arg args[1]; memset(args, 0, sizeof args);
	tyg_addr ap = tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), THR_ARG);
	if (is_scalar(pt)) args[0].val = tyg_load(P, sc(pt), ap, 0); else args[0].mem = ap;
	const tyg_type *fps[1] = { tgtype(pt) };
	tyg_sig *fs = tyg_sig_new(M, tgtype(R), fps, 1, R == T_NEVER_ID ? TYG_SIG_NORETURN : 0);
	tyg_callee c = tyg_indirect(tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), THR_FN), 0));
	if (is_scalar(R)) {
		tyg_val v = tyg_call(P, fs, c, args, 1, NULL, NULL);
		tyg_store(P, sc(R), tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), thr_roff(pt)), v, 0);
	} else if (R == T_NOTHING_ID || R == T_NEVER_ID) tyg_call(P, fs, c, args, 1, NULL, NULL);
	else {
		tyg_addr r = temp(R);
		tyg_call(P, fs, c, args, 1, NULL, &r);
		tyg_copy(P, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(rl, 0), 0), thr_roff(pt)), r, tsize(R));
	}
	if (R == T_NEVER_ID) tyg_unreachable(P); else tyg_ret(P, 0);
	if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in the thread entry for %s)\n", tyg_error(M), type_str(ft)); exit(1); }
}

/* ---- default printers: pf<type>(x: *T, w: *mut Writer), the value as source would write it ---- */

/* the name a struct prints with: Point, Box for an instance of Box[T], Packet.Welcome for a variant */
static const char *deffmt_name(TypeId t) {
	Type *ty = &types.v[t];
	if ((ty->flags & TF_VARIANT) || ty->name == NONE) return type_str(t);
	return str_of(ty->name);
}

#define DF_MAX_ITEMS 16   /* an Array or Map prints this many, then how many more there are */

/* a loop over n items that prints the first DF_MAX_ITEMS, ", " between them, and ", ... N more" after;
   item(i) prints item i. The count n is in nl. */
typedef void (*DfItem)(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il);
static void df_items(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local nl, DfItem item) {
#define W tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(wl, 0), 0), 0)
	tyg_local il = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(il, 0), ic(0), 0);
	tyg_block head = tyg_block_new(P), body = tyg_block_new(P), sep = tyg_block_new(P), put = tyg_block_new(P), done = tyg_block_new(P), more = tyg_block_new(P), end = tyg_block_new(P);
	tyg_jump(P, head);
	tyg_block_set(P, head);
	tyg_val iv = tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0);
	tyg_val n = tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0);
	tyg_val go = tyg_bin(P, TYG_AND, tyg_convert(P, TYG_ZEXT, TYG_I64, tyg_cmp(P, TYG_SLT, iv, n)), tyg_convert(P, TYG_ZEXT, TYG_I64, tyg_cmp(P, TYG_SLT, iv, ic(DF_MAX_ITEMS))));
	tyg_branch(P, tyg_cmp(P, TYG_NE, go, ic(0)), body, done);
	tyg_block_set(P, body);
	tyg_branch(P, tyg_cmp(P, TYG_SGT, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(0)), sep, put);
	tyg_block_set(P, sep);
	put_lit(intern_c(", "), W);
	tyg_jump(P, put);
	tyg_block_set(P, put);
	item(t, k, xl, wl, il);
	tyg_store(P, TYG_I64, tyg_at_local(il, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(1)), 0);
	tyg_jump(P, head);
	tyg_block_set(P, done);
	tyg_branch(P, tyg_cmp(P, TYG_SGT, tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0), ic(DF_MAX_ITEMS)), more, end);
	tyg_block_set(P, more);
	put_lit(intern_c(", ... "), W);
	rtcall("rt_w_i64", 'v', "pl", tyg_addr_of(P, W), tyg_bin(P, TYG_SUB, tyg_load(P, TYG_I64, tyg_at_local(nl, 0), 0), ic(DF_MAX_ITEMS)));
	put_lit(intern_c(" more"), W);
	tyg_jump(P, end);
	tyg_block_set(P, end);
}

/* element il of an Array or Slice (pointer at 0), or of a [N]T (inline) */
static void df_elem(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il) {
	TypeId et = types.v[t].a;
	u32 es = tsize(et);
	tyg_val x = tyg_load(P, TYG_I64, tyg_at_local(xl, 0), 0);
	tyg_val base = types.v[t].kind == TY_FIXED ? x : tyg_load(P, TYG_I64, tyg_at_val(x, 0), 0);
	tyg_val p = tyg_bin(P, TYG_ADD, base, tyg_bin(P, TYG_MUL, tyg_load(P, TYG_I64, tyg_at_local(il, 0), 0), ic(es)));
	put_value(load(tyg_at_val(p, 0), et), et, deffmt_ops.v[deffmt_first.v[k]], W);
}

/* the il-th full slot of a Map: the runtime's table at the pointer, keys at 0, values at 8, used at 16;
   il counts printed entries, the slot index walks on in the local after it */
static __thread tyg_local df_slot;
static void df_entry(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il) {
	(void)il;
	TypeId kt = types.v[t].a, vt = types.v[t].b;
	tyg_block find = tyg_block_new(P), next = tyg_block_new(P), got = tyg_block_new(P);
	tyg_jump(P, find);
	tyg_block_set(P, find);
	tyg_val m = tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(xl, 0), 0), 0), 0);
	tyg_val s = tyg_load(P, TYG_I64, tyg_at_local(df_slot, 0), 0);
	tyg_val used = tyg_load(P, TYG_I8, tyg_at_val(tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 16), 0), s), 0), 0);
	tyg_branch(P, tyg_cmp(P, TYG_EQ, used, tyg_iconst(P, TYG_I8, 1)), got, next);
	tyg_block_set(P, next);
	tyg_store(P, TYG_I64, tyg_at_local(df_slot, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(df_slot, 0), 0), ic(1)), 0);
	tyg_jump(P, find);
	tyg_block_set(P, got);
	m = tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(xl, 0), 0), 0), 0);
	s = tyg_load(P, TYG_I64, tyg_at_local(df_slot, 0), 0);
	u32 first = deffmt_first.v[k];
	tyg_val kp = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 0), 0), tyg_bin(P, TYG_MUL, s, ic(tsize(kt))));
	put_value(load(tyg_at_val(kp, 0), kt), kt, deffmt_ops.v[first], W);
	put_lit(intern_c(": "), W);
	m = tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(xl, 0), 0), 0), 0);
	s = tyg_load(P, TYG_I64, tyg_at_local(df_slot, 0), 0);
	tyg_val vp = tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_val(m, 8), 0), tyg_bin(P, TYG_MUL, s, ic(tsize(vt))));
	if (tsize(vt)) put_value(load(tyg_at_val(vp, 0), vt), vt, deffmt_ops.v[first + 1], W);
	tyg_store(P, TYG_I64, tyg_at_local(df_slot, 0), tyg_bin(P, TYG_ADD, tyg_load(P, TYG_I64, tyg_at_local(df_slot, 0), 0), ic(1)), 0);
}

static void gen_deffmt(u32 k) {
	TypeId t = deffmt_types.v[k];
	Type *ty = &types.v[t];
	u32 first = deffmt_first.v[k];
	P = tyg_proc_begin(M, dfsym[k], dfsig);
	tyg_loc(P, mod_file[0], 1, 1);
	tyg_local xl = tyg_local_new(P, 8, 8), wl = tyg_local_new(P, 8, 8);
	tyg_store(P, TYG_I64, tyg_at_local(xl, 0), tyg_param(P, 0), 0);
	tyg_store(P, TYG_I64, tyg_at_local(wl, 0), tyg_param(P, 1), 0);
#define X(off) tyg_at_val(tyg_load(P, TYG_I64, tyg_at_local(xl, 0), 0), (off))
	char buf[600];
	switch (ty->kind) {
	case TY_STRUCT: {
		/* Point(x = 1, y = 2); Packet.Ping(42) for a variant that wraps one value; Packet.Empty */
		const char *nm = deffmt_name(t);
		if (ty->count == 0) { put_lit(intern_c(nm), W); break; }
		int wrap = (ty->flags & TF_VARIANT) && ty->count == 1 && !strcmp(str_of(tfields.v[ty->fields].name), "value");
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (wrap) snprintf(buf, sizeof buf, "%s(", nm);
			else snprintf(buf, sizeof buf, "%s%s%s = ", i ? ", " : nm, i ? "" : "(", str_of(f.name));
			put_lit(intern_c(buf), W);
			put_value(load(X(f.offset), f.type), f.type, deffmt_ops.v[first + i], W);
		}
		put_lit(intern_c(")"), W);
		break;
	}
	case TY_UNION: {
		/* the tag picks the variant, which prints as the struct it is */
		tyg_val tag = tyg_load(P, TYG_I32, X(0), 0);
		tyg_block done = tyg_block_new(P);
		for (u32 i = 0; i < ty->count; i++) {
			TypeId vt = tfields.v[types.v[t].fields + i].type;
			tyg_block yes = tyg_block_new(P), no = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_EQ, tag, tyg_iconst(P, TYG_I32, (i64)i)), yes, no);
			tyg_block_set(P, yes);
			put_value(gv_mem(X(ty->payload_off)), vt, deffmt_ops.v[first + i], W);
			tyg_jump(P, done);
			tyg_block_set(P, no);
		}
		tyg_jump(P, done);
		tyg_block_set(P, done);
		break;
	}
	case TY_OPT: case TY_RESULT: {
		/* some(x) or none; ok(x) or err(e). The tag: ?T's 1 is some, a Result's 1 is err */
		int opt = ty->kind == TY_OPT;
		tyg_block one = tyg_block_new(P), zero = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_EQ, tyg_load(P, TYG_I32, X(0), 0), tyg_iconst(P, TYG_I32, 1)), one, zero);
		for (int side = 1; side >= 0; side--) {
			tyg_block_set(P, side ? one : zero);
			TypeId pt = opt ? ty->a : (side ? ty->b : ty->a);
			if (opt && !side) put_lit(intern_c("none"), W);
			else {
				put_lit(intern_c(opt ? "some(" : side ? "err(" : "ok("), W);
				if (tsize(pt)) put_value(load(X(ty->payload_off), pt), pt, deffmt_ops.v[first + (!opt && side)], W);
				put_lit(intern_c(")"), W);
			}
			tyg_jump(P, done);
		}
		tyg_block_set(P, done);
		break;
	}
	case TY_ARRAY: case TY_SLICE: case TY_FIXED: {
		/* [1, 2, 3], the first DF_MAX_ITEMS then ", ... N more" */
		tyg_local nl = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(nl, 0), ty->kind == TY_FIXED ? ic(ty->b) : tyg_load(P, TYG_I64, X(8), 0), 0);
		put_lit(intern_c("["), W);
		if (tsize(ty->a)) df_items(t, k, xl, wl, nl, df_elem);
		put_lit(intern_c("]"), W);
		break;
	}
	case TY_MAP: {
		/* {"a": 1, "b": 2} in the table's order; a Map never made prints {} */
		tyg_local nl = tyg_local_new(P, 8, 8);
		df_slot = tyg_local_new(P, 8, 8);
		tyg_store(P, TYG_I64, tyg_at_local(df_slot, 0), ic(0), 0);
		tyg_val m = tyg_load(P, TYG_I64, X(0), 0);
		tyg_block has = tyg_block_new(P), none = tyg_block_new(P), go = tyg_block_new(P);
		tyg_store(P, TYG_I64, tyg_at_local(nl, 0), ic(0), 0);
		tyg_branch(P, tyg_cmp(P, TYG_NE, m, ic(0)), has, none);
		tyg_block_set(P, has);
		tyg_store(P, TYG_I64, tyg_at_local(nl, 0), tyg_load(P, TYG_I64, tyg_at_val(tyg_load(P, TYG_I64, X(0), 0), 24), 0), 0);   /* len */
		tyg_jump(P, go);
		tyg_block_set(P, none);
		tyg_jump(P, go);
		tyg_block_set(P, go);
		put_lit(intern_c("{"), W);
		df_items(t, k, xl, wl, nl, df_entry);
		put_lit(intern_c("}"), W);
		break;
	}
	default: put_lit(intern_c(type_str(t)), W); break;
	}
#undef X
	tyg_ret(P, 0);
	if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in the printer for %s)\n", tyg_error(M), type_str(t)); exit(1); }
}
#undef W

/* The bytes of a static [N]T of numbers whose every element is a constant, or NULL: such a static is
   data in the object, so a generated table costs neither codegen nor startup stores. */
static u8 *const_fixed_bytes(u32 d) {
	TypeId t = decls.v[d].type;
	if (types.v[t].kind != TY_FIXED || !type_is_num(types.v[t].a)) return NULL;
	u32 n = NA(decls.v[d].node), first, cnt; int fill = 0;
	if (n == NONE || node_conv[n] != NONE || (node_cfl[n] & C_FOLD)) return NULL;
	if (NK(n) == N_FIXEDLIT) { u32 rec = NB(n); fill = extra.v[rec] == 0; cnt = extra.v[rec + 1]; first = rec + 2; }
	else if (NK(n) == N_ARRAYLIT) { cnt = NB(n); first = NA(n); }
	else return NULL;
	TypeId et = types.v[t].a;
	u32 es = tsize(et), total = types.v[t].b;
	if (fill ? cnt != 1 : cnt != total) return NULL;
	u8 *bytes = xcalloc((size_t)total * es);
	for (u32 i = 0; i < total; i++) {
		u32 e = extra.v[first + (fill ? 0 : i)];
		if (node_type[e] != et || (node_conv[e] != NONE && node_conv[e] != et)) { free(bytes); return NULL; }
		u64 v;
		int neg = NK(e) == N_UN && NX(e) == T_MINUS && !(node_cfl[e] & C_FOLD);   /* -literal is not folded */
		u32 lit = neg ? NA(e) : e;
		if (node_cfl[e] & C_FOLD) v = nums.v[node_aux[e]];
		else if (NK(lit) == N_INT) { v = nums.v[NA(lit)]; if (type_is_float(et)) { double f = (double)v; memcpy(&v, &f, 8); } }
		else if (NK(lit) == N_FLOAT) v = nums.v[NA(lit)];
		else { free(bytes); return NULL; }
		if (neg && type_is_float(et)) { double f; memcpy(&f, &v, 8); f = -f; memcpy(&v, &f, 8); }
		else if (neg) v = (u64)-(i64)v;
		if (types.v[et].kind == TY_F32) { double f; memcpy(&f, &v, 8); float g = (float)f; memcpy(bytes + (size_t)i * es, &g, 4); }
		else memcpy(bytes + (size_t)i * es, &v, es);   /* little endian, as every target is */
	}
	return bytes;
}

/* the globals a debug build guards (prune_fns): not one that is constant data in the object */
static void settle_globals(void) {
	guards_n = 0;
	if (gen_release || !static_guard) { static_guard = xcalloc(decls.n + 1); return; }
	for (u32 i = 0; i < static_order.n; i++) {
		u32 d = static_order.v[i];
		if (!static_guard[d]) continue;
		u8 *bytes = const_fixed_bytes(d);
		if (bytes || !tsize(decls.v[d].type)) { static_guard[d] = 0; free(bytes); } else guards_n++;
	}
}

static void gen_entry(void) {
	const tyg_type *ps[1];
	tyg_sig *sg = tyg_sig_new(M, tyg_type_scalar(M, TYG_VOID), ps, 0, 0);
	P = tyg_proc_begin(M, tyg_symbol(M, "pmr_entry", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sg);
	frames.n = 0; gloops.n = 0; cur_arena = 0;
	Frame f; memset(&f, 0, sizeof f); f.ret = T_NOTHING_ID;
	vpush(frames, f); cur_frame = 0;
	if (!gen_release) rtcall("rt_debug_on", 'v', "");   /* poison freed arenas */
	trace_in_fn = 0; ss_syms[0] = TYG_NO_SYM;
	if (gen_trace) {   /* once per run: the table for the panic path, and (native) the stack limit and overflow handler */
		tyg_sym ts = tyg_symbol(M, ".Lfntable", 0);
		tyg_data(M, ts, TYG_SECTION_RODATA, trace_blob, trace_blob_len, 4);
		rtcall("rt_trace_init", 'v', "pl", tyg_addr_of(P, tyg_at_sym(ts, 0)), ic(trace_nfn));
	}
	/* imports first, so an initializer that calls into another module finds its statics set;
	   within a module, the order the checker settled them in. Import cycles are an error,
	   so every module has a well-defined place. */
	for (u32 k = 0; k < module_init_order.n; k++) {
		u32 m = module_init_order.v[k];
		for (u32 i = 0; i < static_order.n; i++) {
			u32 d = static_order.v[i];
			if (decls.v[d].mod != m) continue;
			TypeId t = decls.v[d].type;
			if (static_data && static_data[d]) continue;   /* already data in the object */
			GV v = gen_value(NA(decls.v[d].node));
			if (tsize(t)) store(tyg_at_sym(dsym[d], 0), v, t);
			if (static_guard[d]) tyg_store(P, TYG_I8, tyg_at_sym(rsym[d], 0), tyg_iconst(P, TYG_I8, 1), 0);
		}
	}
	if (test_build) {
		/* each test: if the binary was asked for it by name, run it. rt_test_want also answers --list. */
		for (u32 k = 0; k < test_decls.n; k++) {
			u32 d = test_decls.v[k];
			char id[1024]; snprintf(id, sizeof id, "%s.%s", str_of(mods.v[decls.v[d].mod].name), str_of(decls.v[d].name));
			tyg_val want = rtcall("rt_test_want", 'l', "pl", cstr(id), ic((i64)strlen(id)));
			tyg_block run = tyg_block_new(P), next = tyg_block_new(P);
			tyg_branch(P, tyg_cmp(P, TYG_NE, want, ic(0)), run, next);
			tyg_block_set(P, run);
			TypeId R = sigs.v[decls.v[d].aux].ret;
			if (R == T_NOTHING_ID) tyg_call(P, sig_of(decls.v[d].aux), tyg_direct(dsym[d]), NULL, 0, NULL, NULL);
			else {   /* Nothing or E: an err (tag 1) fails the test */
				tyg_addr res = temp(R);
				tyg_call(P, sig_of(decls.v[d].aux), tyg_direct(dsym[d]), NULL, 0, NULL, &res);
				tyg_block failed = tyg_block_new(P);
				tyg_branch(P, tyg_cmp(P, TYG_NE, tyg_load(P, TYG_I32, res, 0), tyg_iconst(P, TYG_I32, 0)), failed, next);
				tyg_block_set(P, failed);
				panic_at(decls.v[d].tok, "test returned an error");
				tyg_block_set(P, next);
				continue;
			}
			tyg_jump(P, next);
			tyg_block_set(P, next);
		}
		tyg_ret(P, 0);
		if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(M)); exit(1); }
		return;
	}
	Sig *ms = &sigs.v[decls.v[main_decl].aux];
	if (main_err_op != NONE) {   /* fn main() -> Nothing or E: an err prints "error: " and E on stderr, and exits 1 */
		TypeId R = ms->ret, E = types.v[R].b;
		tyg_addr res = temp(R);
		tyg_call(P, sig_of(decls.v[main_decl].aux), tyg_direct(dsym[main_decl]), NULL, 0, NULL, &res);
		tyg_block failed = tyg_block_new(P), done = tyg_block_new(P);
		tyg_branch(P, tyg_cmp(P, TYG_NE, tyg_load(P, TYG_I32, res, 0), tyg_iconst(P, TYG_I32, 0)), failed, done);
		tyg_block_set(P, failed);
		tyg_addr w = temp(pr_writer_type);
		tyg_store(P, TYG_I32, w, tyg_iconst(P, TYG_I32, 2), 0);   /* Writer.Stderr */
		put_lit(intern_c("error: "), w);
		put_value(load(addr_off(res, types.v[R].payload_off), E), E, main_err_op, w);
		put_lit(intern_c("\n"), w);
		rtcall("rt_out_end", 'v', "");
		rtcall("rt_exit", 'v', "l", ic(1));
		tyg_jump(P, done);
		tyg_block_set(P, done);
		tyg_ret(P, 0);
		if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(M)); exit(1); }
		return;
	}
	tyg_val r = tyg_call(P, sig_of(decls.v[main_decl].aux), tyg_direct(dsym[main_decl]), NULL, 0, NULL, NULL);
	if (ms->ret == T_INT_ID) rtcall("rt_exit", 'v', "l", r);
	tyg_ret(P, 0);
	if (tyg_proc_end(P)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(M)); exit(1); }
}

/* ---- the program, generated by worker threads: each owns a tinygen module and writes
   one object (or C file) for its share of the functions; worker 0 also writes the
   statics and the entry. ---- */
#include <pthread.h>

typedef struct { int index, count, emit_c; char path[4096]; u32 *fns; u32 nfns; int failed; } Worker;
static u8 *fn_worker;   /* per decl: which worker defines the function */
static u8 *fn_queued;   /* per decl: the function is in fn_order, so some worker defines it */

/* the module part of the object symbols: its name with every other character as _ */
static void sym_mod(u32 m, char *out, size_t cap) {
	snprintf(out, cap, "%s", str_of(mods.v[m].name));
	for (char *q = out; *q; q++) if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9'))) *q = '_';
}
/* per module: 1 when another module's symbols would start the same (std/utf8 and ui/utf8) */
static u8 *mod_sym_dup;
static int cmp_sym_mod(const void *a, const void *b) {
	char x[256], y[256];
	sym_mod(*(const u32 *)a, x, sizeof x); sym_mod(*(const u32 *)b, y, sizeof y);
	return strcmp(x, y);
}
static void find_sym_dups(void) {
	mod_sym_dup = xcalloc(mods.n + 1);
	u32 *units = xcalloc(sizeof(u32) * (mods.n + 1)), n = 0;
	for (u32 m = 0; m < mods.n; m++) if (mods.v[m].unit == m) units[n++] = m;
	qsort(units, n, sizeof *units, cmp_sym_mod);
	for (u32 i = 0; i + 1 < n; i++) if (!cmp_sym_mod(&units[i], &units[i + 1])) mod_sym_dup[units[i]] = mod_sym_dup[units[i + 1]] = 1;
	free(units);
}

/* the object symbol of a function or static: p_<module>_<name>, plus the decl for a generic's instance;
   a module whose name another one shares adds its index: p_<module><index>_<name> */
static void sym_name(u32 d, char *out, size_t cap) {
	Decl *dd = &decls.v[d];
	char mn[256];
	sym_mod(dd->mod, mn, sizeof mn - 12);
	if (mod_sym_dup[dd->mod]) snprintf(mn + strlen(mn), 12, "%u", dd->mod);
	/* an instance, or an op_ function (a module has one per type): the decl index keeps the symbol unique */
	const char *nm = str_of(dd->name);
	if (dd->kind == D_FN && ((dd->flags & DF_INSTANCE) || (nm[0] == 'o' && nm[1] == 'p' && nm[2] == '_'))) snprintf(out, cap, "p_%s_%s_%u", mn, nm, d);
	else snprintf(out, cap, "p_%s_%s", mn, nm);
}

static void *gen_worker(void *arg) {
	Worker *w = arg;
	tyg_target tg = tyg_host_target();
	if (gen_arch >= 0) { tg.arch = (tyg_arch)gen_arch; tg.os = (tyg_os)gen_os; }
	tg.debug_info = gen_dwarf ? TYG_DEBUG_DWARF : TYG_DEBUG_DEFAULT;
	if (w->emit_c) tg.output = TYG_OUTPUT_C;
	gen_c = w->emit_c;
	M = tyg_module_new(tg, mods.v[0].path);
	if (!M) { fprintf(stderr, "tinygen: unsupported target\n"); w->failed = 1; return NULL; }
	ss_syms[0] = TYG_NO_SYM;
	dcap = decls.n + 1;
	dstore = xcalloc(dcap * sizeof *dstore);
	dsym = xcalloc(dcap * sizeof *dsym);
	thsym = xcalloc((spawn_types.n + 1) * sizeof *thsym);
	dfsym = xcalloc((deffmt_types.n + 1) * sizeof *dfsym);
	dbind = xcalloc(dcap * sizeof *dbind);
	if (w->index == 0) static_data = xcalloc(dcap);
	if (guards_n) rsym = xcalloc(dcap * sizeof *rsym);
	sigcache = xcalloc((sigs.n + 1) * sizeof *sigcache);
	tgc = xcalloc((types.n + 1) * sizeof *tgc);
	mod_file = xcalloc(mods.n * sizeof *mod_file);
	for (u32 m = 0; m < mods.n; m++) mod_file[m] = tyg_debug_file(M, mods.v[m].path);
	char name[512];
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind == D_FN && (dd->flags & (DF_GENERIC | DF_BUILTIN))) continue;   /* only its instances exist; a builtin is the compiler's own code */
		if (dd->kind == D_FN && !(dd->flags & DF_INLINE)) {
			if (!fn_queued[d]) continue;   /* never reached: not generated, never called */
			sym_name(d, name, sizeof name);
			/* defined here, or by another worker's object */
			unsigned fl = TYG_SYM_FUNC | TYG_SYM_GLOBAL | (fn_worker[d] == w->index ? 0 : TYG_SYM_FOREIGN);
			/* a weak function is never inlined: tinygen has no noinline, and the C compiler may replace a weak definition */
			if (w->emit_c && fn_noinline && fn_noinline[d] && fn_worker[d] == w->index) fl |= TYG_SYM_WEAK;
			dsym[d] = tyg_symbol(M, name, fl);
		} else if (dd->kind == D_EXTERN) {
			Sig *s = &sigs.v[dd->aux];
			dsym[d] = tyg_symbol(M, s->link != NONE ? str_of(s->link) : str_of(dd->name), TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
		} else if (dd->kind == D_STATIC) {
			if (static_dead && static_dead[d]) continue;   /* a std global nothing reads */
			sym_name(d, name, sizeof name);
			dsym[d] = tyg_symbol(M, name, TYG_SYM_GLOBAL | (w->index == 0 ? 0 : TYG_SYM_FOREIGN));
			TypeId t = dd->type;
			if (static_guard[d]) {
				snprintf(name + strlen(name), sizeof name - strlen(name), ".ready");
				rsym[d] = tyg_symbol(M, name, TYG_SYM_GLOBAL | (w->index == 0 ? 0 : TYG_SYM_FOREIGN));
			}
			if (w->index == 0) {
				u8 *bytes = const_fixed_bytes(d);   /* tinygen keeps the buffer */
				static_data[d] = bytes != NULL;
				if (bytes) tyg_data(M, dsym[d], (dd->flags & DF_MUT) ? TYG_SECTION_DATA : TYG_SECTION_RODATA, bytes, tsize(t), talign(t));
				else tyg_data(M, dsym[d], TYG_SECTION_BSS, NULL, tsize(t) ? tsize(t) : 1, talign(t));
				if (static_guard[d]) tyg_data(M, rsym[d], TYG_SECTION_BSS, NULL, 1, 1);
			}
		}
	}
	/* the thread entries, one per *fn type spawned: pt_fn<type>, which no p_ symbol can be; worker 0 writes them */
	for (u32 k = 0; k < spawn_types.n; k++) {
		snprintf(name, sizeof name, "pt_fn%u", spawn_types.v[k]);
		thsym[k] = tyg_symbol(M, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL | (w->index == 0 ? 0 : TYG_SYM_FOREIGN));
	}
	/* the default printers, one per type a reached print uses: pf<type>; worker 0 writes them */
	{ const tyg_type *ps[2] = { tyg_type_ptr(M), tyg_type_ptr(M) }; dfsig = tyg_sig_new(M, tyg_type_scalar(M, TYG_VOID), ps, 2, 0); }
	for (u32 k = 0; k < deffmt_types.n; k++) {
		if (deffmt_live && !deffmt_live[k]) continue;
		snprintf(name, sizeof name, "pf%u", deffmt_types.v[k]);
		dfsym[k] = tyg_symbol(M, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL | (w->index == 0 ? 0 : TYG_SYM_FOREIGN));
	}
	for (u32 i = 0; i < w->nfns; i++) gen_fn(w->fns[i]);
	if (w->index == 0) for (u32 k = 0; k < deffmt_types.n; k++) if (!deffmt_live || deffmt_live[k]) gen_deffmt(k);
	if (w->index == 0) for (u32 k = 0; k < spawn_types.n; k++) gen_thunk(k);
	if (w->index == 0) gen_entry();
	if (tyg_module_write(M, w->path)) { fprintf(stderr, "tinygen: %s\n", tyg_error(M)); w->failed = 1; }
	tyg_module_free(M);
	return NULL;
}

/* The table the runtime prints frames from.
   Native: one record per function, "symbol\0file\0name\0": the runtime finds a frame's symbol
   in the object's symbol table, and this turns it into the module's file and the source name.
   wasm: u32 {file, name} offsets per function, then the strings; a function's id is its place
   in fn_order. */
static void build_fn_table(int shadow) {
	u32 n = fn_order.n;
	size_t cap = 16;
	for (u32 i = 0; i < n; i++) {
		Decl *dd = &decls.v[fn_order.v[i]];
		cap += strlen(mods.v[toks.v[dd->tok].mod].path) + str_len(dd->name) + 2 + (shadow ? 8 : 512);
	}
	trace_blob = xcalloc(cap);
	size_t at = shadow ? 8 * (size_t)n : 0;
	u32 *offs = (u32 *)trace_blob;
	for (u32 i = 0; i < n; i++) {
		u32 d = fn_order.v[i];
		Decl *dd = &decls.v[d];
		const char *path = mods.v[toks.v[dd->tok].mod].path;
		if (shadow) {
			offs[2 * i] = (u32)at;
		} else {
			char sym[512]; sym_name(d, sym, sizeof sym);
			memcpy(trace_blob + at, sym, strlen(sym)); at += strlen(sym) + 1;
		}
		memcpy(trace_blob + at, path, strlen(path)); at += strlen(path) + 1;
		if (shadow) offs[2 * i + 1] = (u32)at;
		memcpy(trace_blob + at, str_of(dd->name), str_len(dd->name)); at += str_len(dd->name) + 1;
		if (shadow) fn_tid[d] = i + 1;
	}
	trace_nfn = n; trace_blob_len = (u32)at;
}

/* Writes the program as `count` objects (or C files) base.0.o, base.1.o, ...; their
   paths go into `objs`. One worker for a small program, more as it grows. */
int gen_program(const char *base, int emit_c, int threads, char *objs, size_t cap) {
	/* everything the workers read is settled first: layouts, line tables */
	for (u32 t = 0; t < types.n; t++) type_layout(t, NONE);
	find_sym_dups();
	prepare_line_starts();
	u64 work = 0;
	/* a function's size is its nodes, from the one before it in source order: taken before the unreached go */
	u32 *fsize = xcalloc(sizeof(u32) * (decls.n + 1));
	for (u32 i = 0; i < fn_order.n; i++) fsize[fn_order.v[i]] = decls.v[fn_order.v[i]].node - (i ? decls.v[fn_order.v[i - 1]].node : 0);
	if (!getenv("POMAR_KEEP_ALL")) prune_fns();
	else { free(deffmt_live); deffmt_live = NULL; }
	settle_globals();
	for (u32 i = 0; i < fn_order.n; i++) work += fsize[fn_order.v[i]];
	int count = threads;
	/* ~40k nodes per tinygen worker before splitting pays; C compiles are ~50x slower, so the
	   C paths split much finer */
	if (count <= 0) count = (int)(work / (emit_c ? 4000 : 40000)) + 1;
	if (count > 16) count = 16;
	if ((u32)count > fn_order.n) count = fn_order.n ? (int)fn_order.n : 1;
	fn_worker = xcalloc(decls.n + 1);
	fn_queued = xcalloc(decls.n + 1);
	for (u32 i = 0; i < fn_order.n; i++) fn_queued[fn_order.v[i]] = 1;
	fn_tid = xcalloc((decls.n + 1) * sizeof *fn_tid);
	trace_nfn = 0;
	if (gen_trace) build_fn_table(gen_shadow);
	Worker *ws = xcalloc(sizeof(Worker) * (size_t)count);
	for (int k = 0; k < count; k++) {
		ws[k].index = k; ws[k].count = count; ws[k].emit_c = emit_c;
		ws[k].fns = xcalloc(sizeof(u32) * (fn_order.n + 1));
		snprintf(ws[k].path, sizeof ws[k].path, "%s.%d.%s", base, k, emit_c ? "c" : "o");
	}
	/* deal the functions out by size, largest first, to the lightest worker */
	u32 *order = xcalloc(sizeof(u32) * (fn_order.n + 1));
	u64 *size = xcalloc(sizeof(u64) * (fn_order.n + 1));
	for (u32 i = 0; i < fn_order.n; i++) { order[i] = i; size[i] = fsize[fn_order.v[i]]; }
	for (u32 i = 1; i < fn_order.n; i++) { u32 x = order[i], j = i; while (j > 0 && size[order[j - 1]] < size[x]) { order[j] = order[j - 1]; j--; } order[j] = x; }
	u64 *load = xcalloc(sizeof(u64) * (size_t)count);
	for (u32 i = 0; i < fn_order.n; i++) {
		int best = 0;
		for (int k = 1; k < count; k++) if (load[k] < load[best]) best = k;
		u32 d = fn_order.v[order[i]];
		ws[best].fns[ws[best].nfns++] = d;
		load[best] += size[order[i]];
		fn_worker[d] = (u8)best;
	}
	if (count == 1) gen_worker(&ws[0]);
	else {
		pthread_t th[16];
		intern_threads = 1;   /* the workers intern names: the string table takes its lock */
		for (int k = 0; k < count; k++) pthread_create(&th[k], NULL, gen_worker, &ws[k]);
		for (int k = 0; k < count; k++) pthread_join(th[k], NULL);
		intern_threads = 0;
	}
	int failed = 0;
	objs[0] = 0;
	for (int k = 0; k < count; k++) {
		failed |= ws[k].failed;
		size_t l = strlen(objs);
		snprintf(objs + l, cap - l, "%s%s", k ? " " : "", ws[k].path);
	}
	return failed;
}
