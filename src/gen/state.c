/* A part of gen.c, included there: not a translation unit of its own. */
/* ======================================================================
 * State and helpers: the tinygen handles of this worker, where declarations
 * live, types, runtime calls, the call chain, conversions, places.
 * ====================================================================== */

static __thread tyg_module *out_module;
int gen_release;               /* --release: no pointer-store records or poisoning */
int gen_unchecked;             /* --unchecked: + - * wrap and u8(x) truncates */
int gen_arch = -1, gen_os = -1, gen_dwarf;  /* --target: a tyg_arch and tyg_os, -1 for the host; DWARF debug info on Windows */
static __thread tyg_proc *proc;
const char **gen_paths;
static const char *shown_path(u32 m) { return gen_paths ? gen_paths[m] : mods.v[m].path; }
static __thread tyg_file *mod_file;   /* per module: its debug file, -1 until this worker needs it */
static tyg_file mod_file_of(u32 m) {
	if (mod_file[m] < 0) mod_file[m] = tyg_debug_file(out_module, shown_path(m));
	return mod_file[m];
}
/* Checked once, before starting the workers. Declaration ids are unique across
   functions, generic instances and block bodies. */
static u8 *nonneg_local;
static int nonneg_decl(u32 d) { return nonneg_local && d < decls.n && nonneg_local[d]; }

/* Addressable headers can have aliases even when the binding is read-only. */
static int range_unaliased(u32 d) {
	return d < decls.n && !(decls.v[d].flags & DF_ADDR_TAKEN);
}

static __thread int gen_c;     /* this worker writes C */

/* A let's aliasing guarantee is published only after the whole body (and inline
   expansions) has been emitted. An unclassified address use revokes it. */
static __thread VecU32 local_aliasing;
static tyg_val addr_of(tyg_proc *p, tyg_addr a) {
	if (a.kind == TYG_ADDR_LOCAL && (u32)a.base < local_aliasing.n) local_aliasing.v[a.base] = 0;
	return (tyg_addr_of)(p, a);
}
#define tyg_addr_of(p, a) addr_of(p, a)

/* ---- storage of declarations ---- */
/* ST_VAL holds the address of an aggregate parameter. ST_SCALAR holds the value itself.
   ST_BIND: a #block or #text parameter, base is its entry in binds. */
enum { ST_NONE, ST_LOCAL, ST_VAL, ST_BIND, ST_SCALAR };
typedef struct { u32 kind : 3, base : 29; } Store;
static __thread Store *dstore;      /* per decl; zeroed memory, so a worker pays for the pages of its own functions */
/* The symbols of the program, each declared in a worker's module when the worker first defines or names it
   (program.c): a module holds only what its code uses. TYG_NO_SYM until then; in dsym, 0. */
static __thread u32 *dsym;          /* per decl: functions, statics, externs (decl_sym): the symbol + 1, 0 until then */
static __thread tyg_sym *thsym;     /* per spawn_types entry: the thread entry for that *fn type */
static __thread tyg_sym *dfsym;     /* per deffmt_types entry: its printer pf<type>(x: *T, w: *mut Writer) */
static tyg_sym decl_sym(u32 d);
static tyg_sym fn_def_sym(u32 d);
static tyg_sym thread_entry_sym(u32 k);
static tyg_sym printer_sym(u32 k);
static tyg_sym key_call_sym(u32 k, int eq);
static __thread tyg_sig *dfsig;
static __thread tyg_sym *kesym, *khsym;   /* per key_ops triple: keq<type>(a: *T, b: *T) -> i64 and kh<type>(x: *T) -> u64 */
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

/* exit: break in the block leaves the inline call; -1 for a comparator */
typedef struct { u32 body; u32 drec; u32 np; u32 frame; TypeId bt; tyg_block exit; } BlockBind;
static __thread VEC(BlockBind) binds;

static tyg_addr store_addr(Store s) {
	switch (s.kind) {
	case ST_LOCAL: return tyg_at_local(s.base, 0);
	case ST_VAL: return tyg_at_val((tyg_val)s.base, 0);
	case ST_SCALAR: fprintf(stderr, "internal: address requested for an ST_SCALAR declaration\n"); abort();
	}
	fprintf(stderr, "internal: declaration without storage\n");
	abort();
}

/* ---- frames and loops ---- */
typedef struct { int is_inline; tyg_block exit; tyg_addr result; int has_result; TypeId ret; } Frame;
static __thread VEC(Frame) frames;
static __thread u32 cur_frame;
enum { GL_LOOP, GL_BLOCKRUN };
typedef struct { int kind; StrId label; u32 frame; tyg_block brk, cont; int inline_for; } GLoop;
static __thread VEC(GLoop) gloops;
static __thread u32 here_tok = NONE;

/* ---- types ---- */
static tyg_scalar scalar_of(TypeId t) {
	switch (TK(t)) {
	case TY_BOOL: case TY_I8: case TY_U8: return TYG_I8;
	case TY_I16: case TY_U16: return TYG_I16;
	case TY_I32: case TY_U32: return TYG_I32;
	case TY_I64: case TY_U64: return TYG_I64;
	case TY_PTR: case TY_MAP: case TY_THREAD: case TY_CHANNEL: case TY_FNPTR: return TYG_PTR;
	case TY_OPT: return type_opt_niche(t) ? TYG_PTR : TYG_VOID;   /* ?*T is the pointer */
	case TY_F32: return TYG_F32;
	case TY_F64: return TYG_F64;
	}
	return TYG_VOID;
}
static int is_scalar(TypeId t) { return type_is_scalar(t); }
/* gen_program lays out every type before the workers start, and codegen makes none */
static u32 tsize(TypeId t) { return types.v[t].size; }
static u32 talign(TypeId t) { return types.v[t].align ? types.v[t].align : 1; }

static __thread const tyg_type **tgc;   /* per type: its tinygen type in this thread's module */
static const tyg_type *tgrecord(TypeId t);

/* the tinygen type of a value: scalars as themselves, everything else as a record */
static const tyg_type *tgtype(TypeId t) {
	Type *ty = &types.v[t];
	if (tgc[t]) return tgc[t];
	const tyg_type *r;
	switch (type_opt_niche(t) ? TY_PTR : ty->kind) {
	case TY_BOOL: case TY_U8: r = tyg_type_int(out_module, TYG_I8, 0); break;
	case TY_I8: r = tyg_type_int(out_module, TYG_I8, 1); break;
	case TY_I16: r = tyg_type_int(out_module, TYG_I16, 1); break;
	case TY_U16: r = tyg_type_int(out_module, TYG_I16, 0); break;
	case TY_I32: r = tyg_type_int(out_module, TYG_I32, 1); break;
	case TY_U32: r = tyg_type_int(out_module, TYG_I32, 0); break;
	case TY_I64: r = tyg_type_int(out_module, TYG_I64, 1); break;
	case TY_U64: r = tyg_type_int(out_module, TYG_I64, 0); break;
	case TY_F32: r = tyg_type_scalar(out_module, TYG_F32); break;
	case TY_F64: r = tyg_type_scalar(out_module, TYG_F64); break;
	case TY_PTR: case TY_MAP: case TY_THREAD: case TY_CHANNEL: case TY_FNPTR: r = tyg_type_ptr(out_module); break;
	case TY_NOTHING: case TY_NEVER: r = tyg_type_scalar(out_module, TYG_VOID); break;
	default: r = tgrecord(t); break;
	}
	tgc[t] = r;
	return r;
}

/* inside a record a pointer is an 8-byte integer: every layout reserves 8 bytes for
   it, also on wasm32, where a C pointer has 4 */
static const tyg_type *tgfield(TypeId t) {
	int k = TK(t);
	if (k == TY_PTR || k == TY_MAP || k == TY_THREAD || k == TY_CHANNEL || k == TY_FNPTR || type_opt_niche(t)) return tyg_type_scalar(out_module, TYG_I64);
	return tgtype(t);
}

/* the tag of a value of type t at a, as an i32: an enum's tag is one byte (type_tag_size).
   A ?*T has no tag of its own: it reads as 1, some, when the pointer is not null, and a store of its tag
   does nothing, as the pointer written beside it says the same. */
static tyg_val tag_load(tyg_addr a, TypeId t) {
	if (type_opt_niche(t)) return tyg_convert(proc, TYG_ZEXT, TYG_I32, tyg_cmp(proc, TYG_NE, tyg_load(proc, TYG_PTR, a), tyg_null(proc)));
	if (type_tag_size(t) == 1) return tyg_convert(proc, TYG_ZEXT, TYG_I32, tyg_load(proc, TYG_I8, a));
	return tyg_load(proc, TYG_I32, a);
}
static void tag_store_val(tyg_addr a, TypeId t, tyg_val tag32) {
	if (type_opt_niche(t)) return;
	if (type_tag_size(t) == 1) tyg_store(proc, a, tyg_convert(proc, TYG_TRUNC, TYG_I8, tag32));
	else tyg_store(proc, a, tag32);
}
static void tag_store(tyg_addr a, TypeId t, i64 tag) {
	if (type_opt_niche(t)) return;
	if (type_tag_size(t) == 1) tyg_store(proc, a, tyg_iconst(proc, TYG_I8, tag));
	else tyg_store(proc, a, tyg_iconst(proc, TYG_I32, tag));
}

static const tyg_type *tgrecord(TypeId t) {
	Type *ty = &types.v[t];
	/* in C every container header starts with Str's {ptr, len}: a Slice is that record, an Array or a
	   String holds it, so a view and the container it reads have one C type (hdr_word) */
	if (gen_c && ty->kind == TY_SLICE) return tgtype(TYPE_STR);
	tyg_field fsmall[64], *f = fsmall; int n = 0;
	if (ty->count + 4 > 64) f = xrealloc(NULL, (ty->count + 4) * sizeof *f);   /* a record, whatever its field count */
	const tyg_type *i64t = tyg_type_scalar(out_module, TYG_I64), *i32t = tyg_type_scalar(out_module, TYG_I32);
	const tyg_type *tagt = type_tag_size(t) == 1 ? tyg_type_scalar(out_module, TYG_I8) : i32t;
	switch (ty->kind) {
	case TY_STR: case TY_SLICE: f[n].type = i64t; f[n++].offset = 0; f[n].type = i64t; f[n++].offset = 8; break;
	case TY_STRING: case TY_ARRAY:
		if (gen_c) { f[n].type = tgtype(TYPE_STR); f[n++].offset = 0; }
		else { f[n].type = i64t; f[n++].offset = 0; f[n].type = i64t; f[n++].offset = 8; }
		f[n].type = i64t; f[n++].offset = 16;
		break;
	case TY_FIXED:
		/* a record around the array, so it can be passed and returned by value in C too */
		if (tsize(ty->a)) { f[n].type = tyg_type_array(out_module, tgfield(ty->a), ty->b); f[n++].offset = 0; }
		break;
	case TY_STRUCT:
		for (u32 i = 0; i < ty->count; i++) {
			TField fl = tfields.v[types.v[t].fields + i];
			if (!tsize(fl.type)) continue;
			f[n].type = tgfield(fl.type); f[n++].offset = fl.offset;
		}
		break;
	case TY_OPT: f[n].type = tagt; f[n++].offset = 0; if (tsize(ty->a)) { f[n].type = tgfield(ty->a); f[n++].offset = ty->payload_off; } break;
	case TY_RESULT:
		f[n].type = tagt; f[n++].offset = 0;
		if (tsize(ty->a)) { f[n].type = tgfield(ty->a); f[n++].offset = ty->payload_off; }
		if (tsize(ty->b)) { f[n].type = tgfield(ty->b); f[n++].offset = ty->payload_off; }
		break;
	case TY_ENUM: case TY_ERRSET:
		f[n].type = tagt; f[n++].offset = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TypeId vt = tfields.v[types.v[t].fields + i].type;
			if (!tsize(vt)) continue;
			f[n].type = tgfield(vt); f[n++].offset = ty->payload_off;
		}
		break;
	}
	ty = &types.v[t];
	const tyg_type *rec = tyg_type_record(out_module, ty->size ? ty->size : 1, ty->align ? ty->align : 1, f, n);
	if (f != fsmall) free(f);
	return rec;
}

/* Typed memory for the C output (tinygen.h): a tag lets the C compiler keep accesses of different types
   apart. Only memory that is always accessed as its type is tagged: struct fields, elements, derefs and the
   ptr and len of container headers, which share one record so a view and its container agree. Left untyped:
   enum payloads reached through a narrowed local and every header store. */

/* the tinygen field index of the struct field at offset off: tgrecord leaves out the empty fields; -1 for none */
static int tg_field_at(TypeId st, u32 off) {
	Type *ty = &types.v[st];
	int k = 0;
	for (u32 i = 0; i < ty->count; i++) {
		TField fl = tfields.v[ty->fields + i];
		if (!tsize(fl.type)) continue;
		if (fl.offset == off) return k;
		k++;
	}
	return -1;
}

/* a local of type t, in C a variable of t's type */
static tyg_local typed_local(TypeId t) {
	u32 size = tsize(t);
	if (!gen_c || !size) return tyg_local_new(proc, size ? size : 1, talign(t));
	return tyg_local_typed(proc, tgfield(t), talign(t));
}

/* the address `to`, which holds the same address as `from`, with from's type tag */
static tyg_addr same_tag(tyg_addr to, tyg_addr from) {
	to.type = from.type; to.outer = from.outer; to.path_offset = from.path_offset;
	return to;
}

/* the word at off of the container header at a: its ptr (0) and len (8) through Str's {ptr, len} record in
   C, which every header starts with; cap (16) untyped */
static tyg_addr addr_off(tyg_addr a, i64 off);
static tyg_addr hdr_word(tyg_addr a, int off) {
	if (!gen_c || off > 8) return addr_off(a, off);
	const tyg_type *r = tgtype(TYPE_STR);
	return tyg_at_field(tyg_at_type(a, r), r, off / 8);
}

/* Elements and dereferences use their access type, including after a pointer cast.
   For u8 this is uint8_t (unsigned char on our targets), which may alias any object. */
static tyg_addr tag_elem(tyg_addr a, TypeId et) {
	return gen_c && tsize(et) ? tyg_at_type(a, tgfield(et)) : a;
}

/* Release C only: infer_fn_effects builds all four tables before workers start.
   Workers share them read-only until the last join, then free_fn_effects clears all four. */
static u8 *fn_effects;    /* per declaration */
static u64 *param_ro;     /* per function, bit i for a read-only pointer parameter */
static u64 *param_noalias; /* per function, bit i for a provably non-aliasing pointer parameter */
static u8 *param_deref_only; /* per parameter: every use just reads or writes a scalar pointee */
static u64 entry_read_param(Sig *sg);

static tyg_sig *make_fn_sig(Sig *sg, int inferred) {
	const tyg_type *ps[64]; int n = 0;
	for (u32 i = 0; i < sg->np; i++) {
		TypeId pt = sparams.v[sg->pstart + i].type;
		if (TK(pt) == TY_BLOCK || TK(pt) == TY_TEXT) continue;
		ps[n++] = tgtype(pt);
	}
	unsigned fl = sg->ret == TYPE_NEVER ? TYG_SIG_NORETURN : 0;
	u64 ro = 0, access = 0, noalias = 0;
	if (inferred && fn_effects && !sg->is_extern) {
		u8 ef = fn_effects[sg->decl];
		if (!(ef & (EF_WRITES_MEM | EF_UNKNOWN_CALL | EF_ENV))) fl |= TYG_SIG_NO_WRITES;
		if (!(ef & (EF_READS_MUT_GLOBAL | EF_READS_INDIRECT | EF_UNKNOWN_CALL | EF_ENV | EF_WRITES_MEM)))
			fl |= TYG_SIG_VALUE_ONLY;
		if (!(ef & (EF_MAY_TRAP | EF_UNKNOWN_CALL | EF_ENV)) && sg->ret != TYPE_NEVER) fl |= TYG_SIG_RETURNS_NORMALLY;
		ro = param_ro[sg->decl];
		noalias = param_noalias[sg->decl];
		if (ro) access = entry_read_param(sg);
	}
	tyg_sig *sig = tyg_sig_new(out_module, tgtype(sg->ret), ps, n, fl);
	for (u32 i = 0, abi = 0; i < sg->np && i < 64 && (ro || noalias); i++) {
		TypeId pt = sparams.v[sg->pstart + i].type;
		if (TK(pt) == TY_BLOCK || TK(pt) == TY_TEXT) continue;
		if ((ro >> i) & 1) tyg_sig_read_only(sig, (int)abi, (int)((access >> i) & 1));
		if ((noalias >> i) & 1) tyg_sig_noalias(sig, (int)abi);
		abi++;
	}
	return sig;
}

static tyg_sig *sig_of(u32 s) {
	if (!sigcache[s]) sigcache[s] = make_fn_sig(&sigs.v[s], 1);
	return sigcache[s];
}

/* ---- small helpers ---- */
typedef struct { tyg_val val; tyg_addr addr; int mem; int dead; } GenValue;

static tyg_val int_const(i64 v) { return tyg_iconst(proc, TYG_I64, v); }
/* an offset into a typed place leaves its type: the tag would name the wrong field */
static tyg_addr addr_off(tyg_addr a, i64 off) {
	a.offset += off;
	if (off && a.type) a = tyg_at_type(a, NULL);
	return a;
}
static tyg_addr temp(TypeId t) { u32 s = tsize(t); return tyg_at_local(tyg_local_new(proc, s ? s : 1, talign(t)), 0); }
static GenValue gv_val(tyg_val v) { GenValue g; memset(&g, 0, sizeof g); g.val = v; return g; }
static GenValue gv_mem(tyg_addr a) { GenValue g; memset(&g, 0, sizeof g); g.addr = a; g.mem = 1; return g; }

static GenValue load(tyg_addr a, TypeId t) {
	if (is_scalar(t)) return gv_val(tyg_load(proc, scalar_of(t), a));
	return gv_mem(a);
}
static void store(tyg_addr dst, GenValue g, TypeId t) {
	if (g.dead) return;  /* the value of code that never finished */
	if (is_scalar(t)) { tyg_store(proc, dst, g.val); return; }
	u32 s = tsize(t);
	if (s) tyg_move(proc, dst, g.addr, s);
}
static tyg_addr to_mem(GenValue g, TypeId t) {
	if (g.mem) return g.addr;
	tyg_addr a = temp(t);
	tyg_store(proc, a, g.val);
	return a;
}
/* a value kept for later: aggregates are copied so later mutations or reallocations cannot change them */
static GenValue hold(GenValue g, TypeId t) {
	if (!g.mem || g.dead) return g;
	tyg_addr a = temp(t);
	if (tsize(t)) tyg_copy(proc, a, g.addr, tsize(t));
	return gv_mem(a);
}
static GenValue dummy(TypeId t) {
	/* after a Never call the block is terminated: continue in a dead block */
	if (tyg_block_terminated(proc)) tyg_block_set(proc, tyg_block_new(proc));
	GenValue g;
	if (is_scalar(t)) {
		tyg_scalar s = scalar_of(t);
		g = gv_val(s == TYG_PTR ? tyg_null(proc) : s == TYG_F32 || s == TYG_F64 ? tyg_fconst(proc, s, 0) : tyg_iconst(proc, s, 0));
	}
	else g = gv_mem(temp(t));
	g.dead = 1;
	return g;
}
static int terminated(void) { return tyg_block_terminated(proc); }

/* ---- runtime calls ---- */
/* per call site's name and kinds (string literals, so a pointer stands for the text): the symbol and the
   signature, made once per output file; open addressing, the table at least twice the entries */
typedef struct { const char *name, *kinds; char ret; tyg_sym sym; tyg_sig *sig; } RtCall;
static __thread RtCall *rtcalls; static __thread u32 rtcalls_cap, rtcalls_n;
static u32 rtcall_hash(const char *name, const char *kinds, char ret) {
	uintptr_t h = (uintptr_t)name * 31u + (uintptr_t)kinds * 7u + (u8)ret;
	return (u32)(h ^ (h >> 17) ^ (h >> 32));
}
static RtCall *rtcall_slot(const char *name, const char *kinds, char ret) {
	if (2 * (rtcalls_n + 1) > rtcalls_cap) {
		u32 ncap = rtcalls_cap ? 2 * rtcalls_cap : 512;
		RtCall *nt = xcalloc(ncap * sizeof *nt);
		for (u32 i = 0; i < rtcalls_cap; i++) {
			if (!rtcalls[i].name) continue;
			u32 h = rtcall_hash(rtcalls[i].name, rtcalls[i].kinds, rtcalls[i].ret) & (ncap - 1);
			while (nt[h].name) h = (h + 1) & (ncap - 1);
			nt[h] = rtcalls[i];
		}
		free(rtcalls); rtcalls = nt; rtcalls_cap = ncap;
	}
	u32 h = rtcall_hash(name, kinds, ret) & (rtcalls_cap - 1);
	for (; rtcalls[h].name; h = (h + 1) & (rtcalls_cap - 1))
		if (rtcalls[h].name == name && rtcalls[h].kinds == kinds && rtcalls[h].ret == ret) return &rtcalls[h];
	return &rtcalls[h];
}
static const tyg_type *rt_type(char k) {
	return k == 'v' || k == 'n' ? tyg_type_scalar(out_module, TYG_VOID) : k == 'd' ? tyg_type_scalar(out_module, TYG_F64) :
		k == 'f' ? tyg_type_scalar(out_module, TYG_F32) : k == 'p' ? tyg_type_ptr(out_module) : tyg_type_scalar(out_module, TYG_I64);
}
/* argument kinds: 'l' i64, 'p' pointer, 'd' f64, 'f' f32; ret also 'v' nothing, 'n' never returns */
static tyg_val rtcall(const char *name, char ret, const char *kinds, ...) {
	tyg_arg args[16];
	int n = (int)strlen(kinds);
	RtCall *c = rtcall_slot(name, kinds, ret);
	if (!c->name) {
		const tyg_type *ps[16];
		for (int i = 0; i < n; i++) ps[i] = rt_type(kinds[i]);
		c->name = name; c->kinds = kinds; c->ret = ret; rtcalls_n++;
		/* tyg_symbol finds the one symbol of a name that other call sites spell with another pointer */
		c->sym = tyg_symbol(out_module, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
		c->sig = tyg_sig_new(out_module, rt_type(ret), ps, n, ret == 'n' ? TYG_SIG_NORETURN : 0);
	}
	va_list ap; va_start(ap, kinds);
	for (int i = 0; i < n; i++) {
		memset(&args[i], 0, sizeof args[i]);
		args[i].val = va_arg(ap, tyg_val);
	}
	va_end(ap);
	return tyg_call(proc, c->sig, tyg_direct(c->sym), args, n, NULL, NULL);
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
int gen_memtrace;                    /* build with the allocation recorder (--memtrace) */
int gen_shared;                      /* library builds hide internal symbols */
int gen_free_modules;
static __thread int gen_in_main;              /* --memtrace: main's returns call rt_memtrace_scan while its locals are alive */
int gen_shadow;                      /* ... and keep them in a shadow stack: wasm only */
int gen_trace_slots = 65536;         /* rt.c's SS_MAX on wasm */
static u32 *fn_tid;                  /* per decl: function id + 1, 0 for none; only with gen_shadow */
static u32 trace_nfn;
static u8 *trace_blob; static u32 trace_blob_len;
static __thread tyg_sym ss_syms[1] = {TYG_NO_SYM};
static __thread tyg_val trace_me;    /* the current function's frame slot; 0 outside a function */
static __thread int trace_in_fn;
static __thread u32 trace_mod;       /* the file of the function being generated */
static __thread int inline_depth;
static tyg_sym ss_sym(int i) {
	if (ss_syms[i] == TYG_NO_SYM) ss_syms[i] = tyg_symbol(out_module, "rt_ss_top", TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	return ss_syms[i];
}
static void trace_enter(u32 d);
static void trace_pop(void);
static void trace_line(u32 tok);

/* ---- text: string literals, and what the generator writes itself (messages, file paths, printer names) ----
   Workers never intern: the interner stays as the front end left it, so intern_find needs no lock. Text it
   does not hold gets an id of the worker's own, from gen_nstr up, the id the interner would have given it
   at -j 1, so a one-worker build names its .Lstr symbols as before. */
static u32 gen_nstr;                  /* intern_count() when the workers start */
typedef struct { char *s; u32 len, hash; } OwnText;
static __thread VEC(OwnText) own_texts;
static __thread u32 *own_tab, own_cap;   /* open addressing over own_texts: index + 1, 0 for empty */
static const char *text_of(StrId id) { return id < gen_nstr ? str_of(id) : own_texts.v[id - gen_nstr].s; }
static u32 text_len(StrId id) { return id < gen_nstr ? str_len(id) : own_texts.v[id - gen_nstr].len; }
static StrId text_id(const char *s, u32 len) {
	u32 fh = intern_hash(s, len);
	StrId id = intern_find(s, len, fh);
	if (id != NONE) return id;
	if (2 * (own_texts.n + 1) > own_cap) {
		u32 ncap = own_cap ? 2 * own_cap : 256;
		u32 *nt = xcalloc(ncap * sizeof *nt);
		for (u32 i = 0; i < own_texts.n; i++) {
			u32 h = own_texts.v[i].hash & (ncap - 1);
			while (nt[h]) h = (h + 1) & (ncap - 1);
			nt[h] = i + 1;
		}
		free(own_tab); own_tab = nt; own_cap = ncap;
	}
	u32 h = fh & (own_cap - 1);
	for (; own_tab[h]; h = (h + 1) & (own_cap - 1)) {
		OwnText *t = &own_texts.v[own_tab[h] - 1];
		if (t->hash == fh && t->len == len && memcmp(t->s, s, len) == 0) return gen_nstr + own_tab[h] - 1;
	}
	OwnText t = {xrealloc(NULL, (size_t)len + 1), len, fh};
	memcpy(t.s, s, len); t.s[len] = 0;
	vpush(own_texts, t);
	own_tab[h] = own_texts.n;
	return gen_nstr + own_texts.n - 1;
}
static StrId text_c(const char *s) { return text_id(s, (u32)strlen(s)); }
static void own_texts_free(void) {
	for (u32 i = 0; i < own_texts.n; i++) free(own_texts.v[i].s);
	free(own_texts.v); own_texts.v = NULL; own_texts.n = own_texts.cap = 0;
	free(own_tab); own_tab = NULL; own_cap = 0;
}

/* per text id, its rodata symbol, NUL terminated so it doubles as a C string */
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
	tyg_sym sym = tyg_symbol(out_module, name, 0);
	tyg_data(out_module, sym, TYG_SECTION_RODATA, text_of(s), text_len(s) + 1, 1);   /* it copies the bytes */
	strsyms[s] = sym;
	return sym;
}
/* #embed bytes, NUL-terminated like a string literal; tyg_data copies them, so the shared buffer is handed over as it is */
static __thread tyg_sym *embedsyms; static __thread u32 embedsyms_cap;
static tyg_sym embed_sym(u32 e, u32 *len) {
	if (e >= embedsyms_cap) {
		u32 nc = embeds.n;
		embedsyms = xrealloc(embedsyms, nc * sizeof *embedsyms);
		for (u32 i = embedsyms_cap; i < nc; i++) embedsyms[i] = TYG_NO_SYM;
		embedsyms_cap = nc;
	}
	if (embedsyms[e] != TYG_NO_SYM) { *len = embeds.v[e].len; return embedsyms[e]; }
	const char *bytes = embed_bytes(e, len);
	char name[32]; snprintf(name, sizeof name, ".Lembed%u", e);
	tyg_sym sym = tyg_symbol(out_module, name, 0);
	tyg_data(out_module, sym, TYG_SECTION_RODATA, bytes, *len + 1, 1);
	return embedsyms[e] = sym;
}
static tyg_val str_ptr(StrId s) { return tyg_addr_of(proc, tyg_at_sym(str_sym(s), 0)); }
static tyg_val cstr(const char *s) { return str_ptr(text_c(s)); }

/* per module: the text id of its file path, NONE until a worker needs it */
static __thread StrId *mod_path;
static StrId file_str(u32 tok) {
	u32 m = toks.v[tok].mod;
	if (mod_path[m] == NONE) mod_path[m] = text_c(shown_path(m));
	return mod_path[m];
}
static i64 line_of(u32 tok) { u32 l, c; tok_pos(tok, &l, &c); return l; }

static void panic_at(u32 tok, const char *msg) {
	rtcall("rt_panic", 'n', "plpl", cstr(msg), int_const((i64)strlen(msg)), str_ptr(file_str(tok)), int_const(line_of(tok)));
	tyg_unreachable(proc);
}
/* if !ok, panic */
static void check_or_panic(tyg_val ok, u32 tok, const char *msg) {
	tyg_block good = tyg_block_new(proc), bad = tyg_block_new(proc);
	tyg_branch(proc, ok, good, bad);
	tyg_block_set(proc, bad);
	panic_at(tok, msg);
	tyg_block_set(proc, good);
}
static void bounds(tyg_val i, tyg_val len, u32 tok) {
	tyg_block good = tyg_block_new(proc), bad = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_ULT, i, len), good, bad);
	tyg_block_set(proc, bad);
	rtcall("rt_panic_bounds", 'n', "llpl", i, len, str_ptr(file_str(tok)), int_const(line_of(tok)));
	tyg_unreachable(proc);
	tyg_block_set(proc, good);
}

static void trace_enter(u32 d) {
	if (!gen_shadow || !fn_tid[d]) return;
	tyg_val top = tyg_load(proc, TYG_PTR, tyg_at_sym(ss_sym(0), 0));
	tyg_val me = tyg_ptr_add(proc, top, int_const(8));
	/* rt.c's array is gen_trace_slots * 8 bytes, aligned to its size: stepping past its end clears the low bits */
	tyg_val wrapped = tyg_bin(proc, TYG_AND, tyg_convert(proc, TYG_PTRTOINT, TYG_I64, me), int_const((i64)gen_trace_slots * 8 - 1));
	tyg_block good = tyg_block_new(proc), bad = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, wrapped, int_const(0)), bad, good);
	tyg_block_set(proc, bad);
	rtcall("rt_ss_overflow", 'n', "l", int_const(fn_tid[d] - 1));
	tyg_unreachable(proc);
	tyg_block_set(proc, good);
	tyg_store(proc, tyg_at_sym(ss_sym(0), 0), me);
	tyg_store(proc, tyg_at_val(me, 0), tyg_iconst(proc, TYG_I32, fn_tid[d] - 1));
	trace_me = me; trace_in_fn = 1; trace_mod = toks.v[decls.v[d].tok].mod; inline_depth = 0;
}
/* before every return: the caller's frame is the top again */
static void trace_pop(void) {
	if (!trace_in_fn) return;
	tyg_store(proc, tyg_at_sym(ss_sym(0), 0), tyg_ptr_add(proc, trace_me, int_const(-8)));
}
/* A function inlined from another module runs under that module's lines. Natively the line table
   must still say where the call sits, so a row of the call's own line goes first, and a store
   through a local's address (tinygen has no no-op, and drops a plain dead store) gives it an address. On wasm the caller's frame slot gets the line. */
static void anchor_call(u32 tok);
/* before a call: this frame's current line */
static void trace_line(u32 tok) {
	if (!trace_in_fn) return;
	tyg_store(proc, tyg_at_val(trace_me, 4), tyg_iconst(proc, TYG_I32, line_of(tok)));
}
static void anchor_call(u32 tok) {
	if (gen_shadow) { trace_line(tok); return; }
	if (!gen_trace) return;
	u32 line, col; tok_pos(tok, &line, &col);
	tyg_loc(proc, mod_file_of(toks.v[tok].mod), (int)line, (int)col);
	/* through the local's address, or tinygen drops the store with the register-promoted local */
	tyg_val pa = tyg_addr_of(proc, tyg_at_local(tyg_local_new(proc, 1, 1), 0));
	tyg_store(proc, tyg_at_val(pa, 0), tyg_iconst(proc, TYG_I8, 0));
}

/* Debug pointer stores are recorded at their exact destination addresses.
 * The allocator poisons surviving references when the pointed-to memory dies. */
enum { DEST_NONE, DEST_STATIC, DEST_ADDR };

static void record_stores_in(tyg_addr a, TypeId t, int dest_kind, tyg_val dest, u32 tok) {
	if (!(types.v[t].flags & TF_HOLDS_MEM)) return;
	int k = type_opt_niche(t) ? TY_PTR : TK(t);   /* a ?*T is the pointer, null or not */
	switch (k) {
	case TY_PTR: case TY_MAP: case TY_STR: case TY_STRING: case TY_ARRAY: case TY_SLICE: case TY_THREAD: case TY_CHANNEL: {
		/* a pointer, or a header whose first word is the buffer's address */
		tyg_val v = tyg_load(proc, TYG_PTR, a);
		rtcall("rt_record_pointer_store", 'v', "pppl", dest, v, str_ptr(file_str(tok)), int_const(line_of(tok)));
		return;
	}
	case TY_STRUCT:
		for (u32 i = 0; i < types.v[t].count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (tsize(f.type)) record_stores_in(addr_off(a, f.offset), f.type, dest_kind, tyg_ptr_add(proc, dest, int_const(f.offset)), tok);
		}
		return;
	case TY_FIXED: {
		/* every element, in a loop */
		TypeId et = types.v[t].a; u32 es = tsize(et);
		tyg_local il = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(il, 0), int_const(0));
		tyg_block head = tyg_block_new(proc), body = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(types.v[t].b)), body, done);
		tyg_block_set(proc, body);
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
		record_stores_in(tyg_at_val(tyg_ptr_add(proc, tyg_addr_of(proc, a), tyg_bin(proc, TYG_MUL, iv, int_const(es))), 0), et, dest_kind,
			tyg_ptr_add(proc, dest, tyg_bin(proc, TYG_MUL, iv, int_const(es))), tok);
		tyg_store(proc, tyg_at_local(il, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(1)));
		tyg_jump(proc, head);
		tyg_block_set(proc, done);
		return;
	}
	case TY_OPT: case TY_RESULT: case TY_ENUM: case TY_ERRSET: {
		/* the payload that the tag says is there */
		tyg_val tag = tag_load(a, t);
		tyg_block done = tyg_block_new(proc);
		u32 po = types.v[t].payload_off, cnt = k == TY_OPT ? 1 : k == TY_RESULT ? 2 : types.v[t].count;
		for (u32 i = 0; i < cnt; i++) {
			TypeId pt = k == TY_OPT ? types.v[t].a : k == TY_RESULT ? (i ? types.v[t].b : types.v[t].a) : tfields.v[types.v[t].fields + i].type;
			if (!tsize(pt) || !(types.v[pt].flags & TF_HOLDS_MEM)) continue;
			i64 tv = k == TY_OPT ? 1 : k == TY_ERRSET ? types.v[pt].tag : i;
			tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, tv)), yes, no);
			tyg_block_set(proc, yes);
			record_stores_in(addr_off(a, po), pt, dest_kind, tyg_ptr_add(proc, dest, int_const(po)), tok);
			tyg_jump(proc, done);
			tyg_block_set(proc, no);
		}
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return;
	}
	}
}

/* record the pointers in the value g of type t about to be stored; dest is an address inside the place */
static void record_pointer_stores(GenValue g, TypeId t, int dest_kind, tyg_val dest, u32 tok) {
	if (gen_release || dest_kind == DEST_NONE || g.dead) return;
	if (!(types.v[t].flags & TF_HOLDS_MEM)) return;
	record_stores_in(to_mem(g, t), t, dest_kind, dest, tok);
}

/* a local that holds a pointer or a slice is recorded like a field, so it traps once a growth or a free moves
   what it points at; a local Str, Array or struct is not: a copy into those is not tracked */
static int tracked_local(TypeId t) { return TK(t) == TY_PTR || TK(t) == TY_SLICE || type_opt_niche(t); }

static int can_bind_scalar(u32 d) {
	Decl *decl = &decls.v[d];
	TypeId t = decl->type;
	return (decl->flags & (DF_RO | DF_MUT | DF_ADDR_TAKEN)) == DF_RO && is_scalar(t) &&
		TK(t) != TY_MAP && TK(t) != TY_CHANNEL && TK(t) != TY_THREAD && (gen_release || !tracked_local(t));
}

/* where a place lives: a plain local (recorded only as tracked_local says), a static, or
   anywhere behind a pointer or container, which the destination address tells */
static int place_dest(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d != NONE && decls.v[d].kind == D_STATIC) return DEST_STATIC;
		return d != NONE && dstore[d].kind == ST_LOCAL && tracked_local(node_type[n]) ? DEST_ADDR : DEST_NONE;
	}
	case N_FIELDX: return DEST_ADDR;
	case N_INDEX:
		/* an element of a [N]T lives where the array does */
		return DEST_ADDR;
	case N_DEREF: return DEST_ADDR;
	case N_MARK: return place_dest(NA(n));
	}
	return DEST_NONE;
}

static GenValue gen_expr(u32 n);
static GenValue gen_value(u32 n);
static tyg_addr gen_place(u32 n);
static tyg_val hdr_field(tyg_val h, int off);
static tyg_val hdr_ptr(tyg_val h, int off);
static tyg_val map_word(tyg_val h, int off);
static __thread u32 map_insert_place = NONE;   /* the m[k] of a set m[k] = v being generated: the slot is made */
static void gen_stmt(u32 n);
static void gen_block(u32 n);
static GenValue convert(GenValue g, TypeId from, TypeId to, u32 tok);
static int arg_is_immutable_or_fresh(u32 a);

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
	tyg_scalar fs = scalar_of(from), ts = scalar_of(to);
	if (fs == TYG_PTR && ts == TYG_PTR) return v;
	if (fs == TYG_PTR) {
		if (TK(to) == TY_BOOL) return tyg_cmp(proc, TYG_NE, v, tyg_null(proc));
		return tyg_convert(proc, TYG_PTRTOINT, ts, v);
	}
	if (ts == TYG_PTR) {
		if (type_is_signed(from) && type_bits(from) < 64) v = tyg_convert(proc, TYG_SEXT, TYG_I64, v);
		return tyg_convert(proc, TYG_INTTOPTR, TYG_PTR, v);
	}
	int fi = type_is_int(from) || TK(from) == TY_BOOL;
	int ti = type_is_int(to) || TK(to) == TY_BOOL;
	if (fi && ti) {
		int fb = type_bits(from), tb = type_bits(to);
		if (TK(to) == TY_BOOL) return tyg_cmp(proc, TYG_NE, v, tyg_iconst(proc, fs, 0));
		if (fb == tb) return v;
		if (tb < fb) return tyg_convert(proc, TYG_TRUNC, ts, v);
		return tyg_convert(proc, type_is_signed(from) ? TYG_SEXT : TYG_ZEXT, ts, v);
	}
	if (fi && !ti) return tyg_convert(proc, type_is_signed(from) ? TYG_SITOF : TYG_UITOF, ts, v);
	if (!fi && ti) return tyg_convert(proc, type_is_signed(to) ? TYG_FTOSI : TYG_FTOUI, ts, v);
	if (fs == ts) return v;
	return tyg_convert(proc, fs == TYG_F32 ? TYG_FEXT : TYG_FTRUNC, ts, v);
}


static GenValue convert(GenValue g, TypeId from, TypeId to, u32 tok) {
	if (from == to || to == NONE) return g;
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_NEVER || f->kind == TY_BAD) return dummy(to);
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) return gv_val(num_convert(g.val, from, to));
	if ((f->kind == TY_PTR && t->kind == TY_PTR) || (f->kind == TY_FNPTR && t->kind == TY_FNPTR)) return g;
	if ((f->flags & TF_VARIANT) && f->a == to) {
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tag_store(a, to, f->b);
		if (tsize(from)) tyg_copy(proc, addr_off(a, types.v[to].payload_off), g.addr, tsize(from));
		return gv_mem(a);
	}
	if (t->kind == TY_ERRSET && (f->flags & TF_ERROR)) {
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tag_store(a, to, f->tag);
		if (tsize(from)) tyg_copy(proc, addr_off(a, types.v[to].payload_off), g.addr, tsize(from));
		return gv_mem(a);
	}
	if (t->kind == TY_ERRSET && f->kind == TY_ERRSET) {
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tyg_copy(proc, a, g.addr, 4);
		u32 ps = f->size - f->payload_off;
		if (ps) tyg_copy(proc, addr_off(a, t->payload_off), addr_off(g.addr, f->payload_off), ps);
		return gv_mem(a);
	}
	if (t->kind == TY_OPT && f->kind == TY_OPT && type_is_error(f->a)) {
		/* ?Small as ?Big: none stays none, the error widens */
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tyg_addr src = to_mem(g, from);
		tyg_block is_some = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, tag_load(src, from), tyg_iconst(proc, TYG_I32, 0)), is_some, done);
		tyg_block_set(proc, is_some);
		tag_store(a, to, 1);
		store(addr_off(a, types.v[to].payload_off), convert(load(addr_off(src, types.v[from].payload_off), f->a), f->a, t->a, tok), t->a);
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_mem(a);
	}
	if (t->kind == TY_OPT && f->kind == TY_OPT) return g;   /* ?*mut T as ?*T: the same pointer */
	if (t->kind == TY_OPT) {
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		if (f->kind == TY_NONE_LIT) return load(a, to);
		GenValue inner = convert(g, from, types.v[to].a, tok);
		tag_store(a, to, 1);
		store(addr_off(a, types.v[to].payload_off), inner, types.v[to].a);
		return load(a, to);
	}
	if (t->kind == TY_RESULT && f->kind == TY_RESULT) {
		/* the same tag; ok copies the value, err widens the error. Both payloads may sit at other offsets */
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tyg_addr src = to_mem(g, from);
		tyg_val tag = tag_load(src, from);
		tag_store_val(a, to, tag);
		tyg_block is_ok = tyg_block_new(proc), is_err = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, 0)), is_ok, is_err);
		tyg_block_set(proc, is_ok);
		TypeId value = types.v[to].a, narrow = types.v[from].b, wide = types.v[to].b;
		u32 from_off = types.v[from].payload_off, to_off = types.v[to].payload_off;
		if (tsize(value)) tyg_copy(proc, addr_off(a, to_off), addr_off(src, from_off), tsize(value));
		tyg_jump(proc, done);
		tyg_block_set(proc, is_err);
		store(addr_off(a, to_off), convert(load(addr_off(src, from_off), narrow), narrow, wide, tok), wide);
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_mem(a);
	}
	if (t->kind == TY_RESULT) {
		/* an error becomes err, anything else ok (the checker ruled out a T that is an error) */
		int is_err = (f->flags & TF_ERROR) || f->kind == TY_ERRSET;
		TypeId pt = is_err ? t->b : t->a;
		GenValue inner = convert(g, from, pt, tok);
		tyg_addr a = temp(to);
		tyg_zero(proc, a, tsize(to));
		tag_store(a, to, is_err ? 1 : 0);
		if (tsize(pt)) store(addr_off(a, types.v[to].payload_off), inner, pt);
		return gv_mem(a);
	}
	if ((f->kind == TY_STRING && t->kind == TY_STR) || (f->kind == TY_ARRAY && t->kind == TY_SLICE) || (f->kind == TY_SLICE && t->kind == TY_SLICE)) {
		/* the first two words are the same: a fresh header over the same buffer (a writable slice read as a read-only one too) */
		tyg_addr a = temp(to);
		tyg_copy(proc, a, g.addr, 16);
		return gv_mem(a);
	}
	if (f->kind == TY_FIXED && t->kind == TY_SLICE) {
		/* the [N]T is not copied: a place's own memory, or the temporary a value already sits in */
		tyg_addr a = temp(to);
		tyg_store(proc, a, tyg_addr_of(proc, to_mem(g, from)));
		tyg_store(proc, addr_off(a, 8), int_const(f->b));
		return gv_mem(a);
	}
	if (f->kind == TY_PTR && t->kind == TY_SLICE) {
		/* &mut buf as a []mut T: a header of its own over the source's elements */
		TypeId src = f->a;
		tyg_addr a = temp(to);
		tyg_local pl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(pl, 0), g.mem ? tyg_load(proc, TYG_PTR, g.addr) : g.val);
		tyg_val p = tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0));
		if (TK(src) == TY_FIXED) {
			tyg_store(proc, a, p);
			tyg_store(proc, addr_off(a, 8), int_const(types.v[src].b));
		} else tyg_copy(proc, a, tyg_at_val(p, 0), 16);
		return gv_mem(a);
	}
	fprintf(stderr, "internal: no conversion from %s to %s\n", type_str(from), type_str(to));
	abort();
}

/* ---- places ---- */
static tyg_addr addr_of_expr(u32 n);

static u32 narrow_off(u32 n) { return node_aux[n] >> 20; }
static u32 field_off(u32 n) { return node_aux[n]; }   /* a field's aux is its whole offset: only a narrowed local packs one */

static tyg_addr ident_addr(u32 n) {
	u32 d = node_ref[n];
	if (decls.v[d].kind == D_STATIC) return tyg_at_sym(decl_sym(d), 0);
	return store_addr(dstore[d]);
}

/* an assert's parts being kept (C_CAPTURE): their slots, and a flag each that says the part ran */
typedef struct { u32 n; const u32 *node; tyg_addr *slot; tyg_local *ran; } ACapGen;
static __thread ACapGen *acap_cur;
static COLD void acap_keep(u32 n, GenValue g, const tyg_addr *place) {
	ACapGen *c = acap_cur;
	if (!c || terminated() || g.dead) return;
	for (u32 i = 0; i < c->n; i++) {
		if (c->node[i] != n) continue;
		TypeId t = node_type[n];
		if (place) { if (tsize(t)) tyg_copy(proc, c->slot[i], *place, tsize(t)); }
		else store(c->slot[i], g, t);
		tyg_store(proc, tyg_at_local(c->ran[i], 0), tyg_iconst(proc, TYG_I8, 1));
		return;
	}
}

/* a part generated a second time, inside its own capture: kept once */
static __thread u32 acap_inside = NONE;
static COLD tyg_addr gen_place_kept(u32 n) {
	u32 outer = acap_inside; acap_inside = n;
	tyg_addr a = gen_place(n);
	acap_inside = outer;
	GenValue g; memset(&g, 0, sizeof g);
	acap_keep(n, g, &a);
	return a;
}
static COLD GenValue gen_expr_kept(u32 n) {
	u32 outer = acap_inside; acap_inside = n;
	GenValue g = gen_expr(n);
	acap_inside = outer;
	acap_keep(n, g, NULL);
	return g;
}

/* the field n lies in the payload of a narrowed local, which the enum's record also covers: left untyped */
static int in_narrowed(u32 n) {
	while (NK(n) == N_FIELDX && !(node_cfl[n] & C_AUTODEREF)) {
		n = NA(n);
		while (NK(n) == N_MARK) n = NA(n);
	}
	return (NK(n) == N_IDENT || NK(n) == N_QUAL) && (node_cfl[n] & C_NARROW);
}

static COLD GenValue gen_dumped(u32 n, tyg_addr *place);
static void range_store_barrier(u32 place);
static __thread u32 dump_busy = NONE;
#include "ranges.c"

static tyg_addr gen_place(u32 n) {
	if (UNLIKELY(NF(n) & F_DUMP) && n != dump_busy) { range_store_barrier(NONE); tyg_addr a; gen_dumped(n, &a); return a; }
	if ((node_cfl[n] & C_CAPTURE) && n != acap_inside) return gen_place_kept(n);
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		tyg_addr a = ident_addr(n);
		return (node_cfl[n] & C_NARROW) ? addr_off(a, narrow_off(n)) : a;
	}
	case N_FIELDX: {
		tyg_addr a;
		TypeId bt = node_type[NA(n)];
		if (node_cfl[n] & C_AUTODEREF) { a = tyg_at_val(gen_value(NA(n)).val, 0); bt = types.v[bt].a; }
		else a = addr_of_expr(NA(n));
		if (gen_c && TK(bt) == TY_STRUCT && tsize(node_type[n]) && !in_narrowed(n)) {
			int k = tg_field_at(bt, field_off(n));
			if (k >= 0) { const tyg_type *rec = tgtype(bt); return tyg_at_field(tyg_at_type(a, rec), rec, k); }
		}
		return addr_off(a, field_off(n));
	}
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		tyg_addr h;
		if (TK(bt) == TY_PTR) { h = tyg_at_val(gen_value(NA(n)).val, 0); bt = types.v[bt].a; }
		else h = addr_of_expr(NA(n));
		if (TK(bt) == TY_MAP) {
			range_store_barrier(NONE);
			/* m[k]: the value's slot; set m[k] = v makes the slot, every other access needs the key */
			TypeId kt = types.v[bt].a, vt = types.v[bt].b;
			tyg_local ml = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(ml, 0), tyg_load(proc, TYG_PTR, h));
			GenValue kg = gen_value(NB(n));
			if (map_insert_place == n && kg.mem && kg.addr.kind == TYG_ADDR_VAL && !arg_is_immutable_or_fresh(NB(n)))
				kg = hold(kg, kt);
			tyg_addr k = to_mem(kg, kt);
			tyg_local sl = tyg_local_new(proc, 8, 8);
			if (map_insert_place == n) {
				tyg_local fresh = tyg_local_new(proc, 8, 8);
				tyg_val slot = rtcall("rt_map_insert", 'l', "ppppl", tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)), tyg_addr_of(proc, k),
					tyg_addr_of(proc, tyg_at_local(fresh, 0)), str_ptr(file_str(NT(n))), int_const(line_of(NT(n))));
				tyg_store(proc, tyg_at_local(sl, 0), slot);
				tyg_val mp = tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0));
				tyg_val kp = tyg_ptr_add(proc, map_word(mp, 0), tyg_bin(proc, TYG_MUL, slot, int_const(tsize(kt))));
				record_pointer_stores(gv_mem(k), kt, DEST_ADDR, kp, NT(n));
				if (type_is_own(vt)) {
					/* an own value goes into a new entry only: the one there would be lost */
					tyg_block fine = tyg_block_new(proc), dup = tyg_block_new(proc);
					tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tyg_load(proc, TYG_I64, tyg_at_local(fresh, 0)), int_const(1)), fine, dup);
					tyg_block_set(proc, dup);
					rtcall("rt_panic_key_dup", 'n', "pl", str_ptr(file_str(NT(n))), int_const(line_of(NT(n))));
					tyg_unreachable(proc);
					tyg_block_set(proc, fine);
				}
			} else {
				tyg_val slot = rtcall("rt_map_find", 'l', "pp", tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)), tyg_addr_of(proc, k));
				tyg_store(proc, tyg_at_local(sl, 0), slot);
				tyg_block good = tyg_block_new(proc), bad = tyg_block_new(proc);
				tyg_branch(proc, tyg_cmp(proc, TYG_SGE, slot, int_const(0)), good, bad);
				tyg_block_set(proc, bad);
				rtcall("rt_panic_key", 'n', "pl", str_ptr(file_str(NT(n))), int_const(line_of(NT(n))));
				tyg_unreachable(proc);
				tyg_block_set(proc, good);
			}
			tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0));
			tyg_val vp = tyg_ptr_add(proc, map_word(m, 8), tyg_bin(proc, TYG_MUL, tyg_load(proc, TYG_I64, tyg_at_local(sl, 0)), int_const(tsize(vt))));
			return tyg_at_val(vp, 0);
		}
		if (TK(bt) == TY_FIXED) {
			/* inline elements: the base address plus index * size, checked against the constant length */
			tyg_val idx = gen_value(NB(n)).val;
			if (scalar_of(node_type[NB(n)]) != TYG_I64 && !(node_cfl[NB(n)] & C_CONV)) idx = num_convert(idx, node_type[NB(n)], TYPE_INT);
			if (!index_in_bounds(NA(n), NB(n), bt)) bounds(idx, int_const(types.v[bt].b), NT(n));
			u32 es = tsize(node_type[n]);
			return tag_elem(tyg_at_val(tyg_ptr_add(proc, tyg_addr_of(proc, h), es == 1 ? idx : tyg_bin(proc, TYG_MUL, idx, int_const(es))), 0), node_type[n]);
		}
		tyg_val idx = gen_value(NB(n)).val;
		if (scalar_of(node_type[NB(n)]) != TYG_I64 && !(node_cfl[NB(n)] & C_CONV)) idx = num_convert(idx, node_type[NB(n)], TYPE_INT);
		TypeId st = unchecked_slice_inner(bt);
		if (st != NONE) {
			const tyg_type *rec = tgtype(bt);
			h = tyg_at_field(tyg_at_type(h, rec), rec, 0);
		}
		tyg_val ptr = tyg_load(proc, TYG_PTR, hdr_word(h, 0));
		if ((st == NONE || !build_release) && !index_in_bounds(NA(n), NB(n), bt))
			bounds(idx, tyg_load(proc, TYG_I64, hdr_word(h, 8)), NT(n));
		u32 es = tsize(node_type[n]);
		tyg_val off = es == 1 ? idx : tyg_bin(proc, TYG_MUL, idx, int_const(es));
		return tag_elem(tyg_at_val(tyg_ptr_add(proc, ptr, off), 0), node_type[n]);
	}
	case N_DEREF: return tag_elem(tyg_at_val(gen_value(NA(n)).val, 0), node_type[n]);
	case N_MARK: return gen_place(NA(n));
	}
	/* not a place: materialize */
	GenValue g = gen_value(n);
	return to_mem(g, (node_cfl[n] & C_CONV) ? conv_of(n) : node_type[n]);
}

static int gen_is_place(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		return d != NONE && !(node_cfl[n] & C_BUILTIN) && (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_PARAM || decls.v[d].kind == D_STATIC);
	}
	case N_FIELDX: return 1;
	case N_INDEX: case N_DEREF: return 1;
	case N_MARK: return gen_is_place(NA(n));
	}
	return 0;
}

/* the address of an aggregate-valued expression without converting it */
static tyg_addr addr_of_expr(u32 n) {
	if (gen_is_place(n)) return gen_place(n);
	GenValue g = gen_expr(n);
	return to_mem(g, node_type[n]);
}
