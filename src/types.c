/* The type table: interning of structural types, layout, and the flags the
 * checker leans on (own, holds memory, contains *mut). */
#include "sema.h"

VecType types;
VecTField tfields;
VecDecl decls;
VecSigParam sparams;
VecSig sigs;
TypeId T_SOURCELOC;
int type_cycle;

static u32 *ttab; static u32 ttab_cap, ttab_n;

static u32 thash(int kind, u32 a, u32 b) { return (u32)kind * 2654435761u ^ a * 40503u ^ b * 2246822519u; }

static void ttab_grow(void) {
	u32 ncap = ttab_cap ? ttab_cap * 2 : 1024;
	u32 *nt = xrealloc(NULL, ncap * sizeof *nt);
	memset(nt, 0xff, ncap * sizeof *nt);
	for (u32 i = 0; i < ttab_cap; i++) if (ttab[i] != NONE) {
		Type *t = &types.v[ttab[i]];
		u32 h = thash(t->kind, t->a, t->b) & (ncap - 1);
		while (nt[h] != NONE) h = (h + 1) & (ncap - 1);
		nt[h] = ttab[i];
	}
	free(ttab); ttab = nt; ttab_cap = ncap;
}

static TypeId intern_type(int kind, u32 a, u32 b) {
	if ((ttab_n + 1) * 2 >= ttab_cap) ttab_grow();
	u32 h = thash(kind, a, b) & (ttab_cap - 1);
	while (ttab[h] != NONE) {
		Type *t = &types.v[ttab[h]];
		if (t->kind == kind && t->a == a && t->b == b) return ttab[h];
		h = (h + 1) & (ttab_cap - 1);
	}
	Type t = {0}; t.kind = (u8)kind; t.a = a; t.b = b; t.decl = NONE; t.name = NONE; t.tag = NONE; t.targs = NONE;
	vpush(types, t);
	ttab[h] = types.n - 1; ttab_n++;
	return types.n - 1;
}

TypeId type_new(int kind, StrId name) {
	Type t = {0}; t.kind = (u8)kind; t.name = name; t.decl = NONE; t.tag = NONE; t.a = t.b = NONE; t.targs = NONE;
	vpush(types, t);
	return types.n - 1;
}

TypeId type_ptr(TypeId to, int mut) { return intern_type(TY_PTR, to, mut ? 1 : 0); }
u32 array_decl = NONE, slice_decl = NONE, map_decl = NONE, string_decl = NONE, pool_decl = NONE, handle_decl = NONE, thread_decl = NONE, channel_decl = NONE;
/* every Array(T) and Map(K, V) is the type the prelude's generic struct declares: dot-calls and field
   visibility find the prelude module through decl */
TypeId type_array(TypeId elem) {
	TypeId t = intern_type(TY_ARRAY, elem, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = array_decl;
	return t;
}
TypeId type_slice(TypeId elem) {
	TypeId t = intern_type(TY_SLICE, elem, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = slice_decl;
	return t;
}
TypeId type_pool(TypeId elem) {
	TypeId t = intern_type(TY_POOL, elem, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = pool_decl;
	return t;
}
TypeId type_handle(TypeId elem) {
	TypeId t = intern_type(TY_HANDLE, elem, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = handle_decl;
	return t;
}
TypeId type_thread(TypeId result) {
	TypeId t = intern_type(TY_THREAD, result, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = thread_decl;
	return t;
}
TypeId type_channel(TypeId msg) {
	TypeId t = intern_type(TY_CHANNEL, msg, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = channel_decl;
	return t;
}
TypeId type_fixed(TypeId elem, u32 n, u32 tok) {
	TypeId t = intern_type(TY_FIXED, elem, n);
	if (types.v[t].fields == 0) types.v[t].fields = tok;   /* where own-ness errors point */
	return t;
}
TypeId type_map(TypeId k, TypeId v) {
	TypeId t = intern_type(TY_MAP, k, v);
	if (types.v[t].decl == NONE) types.v[t].decl = map_decl;
	return t;
}

/* Array(T) is { ptr: *mut T, len: int, cap: int } and a Map is { handle: *mut u8 }, all private (the layouts
   the runtime and gen use). Seeded on first need, with the type arguments recorded like an instance's. */
void type_seed_fields(TypeId t) {
	if (types.v[t].count || (types.v[t].kind != TY_ARRAY && types.v[t].kind != TY_MAP && types.v[t].kind != TY_SLICE)) return;
	if (types.v[t].kind == TY_SLICE) {
		/* Slice(T) is { ptr: *mut T, len: int }, both public: they read and write like any struct's fields */
		TypeId a = types.v[t].a;
		u32 first = tfields.n;
		TField f0 = {intern_c("ptr"), type_ptr(a, 1), 0, NONE, 0}, f1 = {intern_c("len"), T_INT_ID, 8, NONE, 0};
		vpush(tfields, f0); vpush(tfields, f1);
		types.v[t].fields = first; types.v[t].count = 2;
		types.v[t].targs = extra.n;
		vpush(extra, 1); vpush(extra, a);
		return;
	}
	int arr = types.v[t].kind == TY_ARRAY;
	TypeId a = types.v[t].a, b = types.v[t].b;
	TypeId pt = type_ptr(arr ? a : T_U8_ID, 1);
	u32 first = tfields.n;
	TField f0 = {intern_c(arr ? "ptr" : "handle"), pt, 0, NONE, 1};
	vpush(tfields, f0);
	if (arr) {
		TField f1 = {intern_c("len"), T_INT_ID, 8, NONE, 1}, f2 = {intern_c("cap"), T_INT_ID, 16, NONE, 1};
		vpush(tfields, f1); vpush(tfields, f2);
	}
	types.v[t].fields = first; types.v[t].count = arr ? 3 : 1;
	types.v[t].targs = extra.n;
	vpush(extra, arr ? 1 : 2); vpush(extra, a);
	if (!arr) vpush(extra, b);
}
TypeId type_tparam(u32 index) { return intern_type(TY_TPARAM, index, 0); }
TypeId type_opt(TypeId t) { return intern_type(TY_OPT, t, 0); }
TypeId type_result(TypeId ok, TypeId err) { return intern_type(TY_RESULT, ok, err); }

static void fixed(int kind, const char *name, u32 size) {
	TypeId t = type_new(kind, intern_c(name));
	types.v[t].size = size; types.v[t].align = size ? size : 1;
	types.v[t].flags = TF_DONE;
}

void types_init(void) {
	fixed(TY_BAD, "<error>", 0);
	fixed(TY_NOTHING, "Nothing", 0);
	fixed(TY_NEVER, "Never", 0);
	fixed(TY_BOOL, "bool", 1);
	fixed(TY_I8, "i8", 1); fixed(TY_I16, "i16", 2); fixed(TY_I32, "i32", 4); fixed(TY_I64, "int", 8);
	fixed(TY_U8, "u8", 1); fixed(TY_U16, "u16", 2); fixed(TY_U32, "u32", 4); fixed(TY_U64, "u64", 8);
	fixed(TY_F32, "f32", 4); fixed(TY_F64, "f64", 8);
	fixed(TY_NONE_LIT, "none", 0);
	fixed(TY_STR, "Str", 16); types.v[T_STR_ID].align = 8; types.v[T_STR_ID].flags |= TF_HOLDS_MEM;
	fixed(TY_STRING, "String", 24); types.v[T_STRING_ID].align = 8; types.v[T_STRING_ID].flags |= TF_HOLDS_MEM;
	/* SourceLoc { file: Str, line: int } */
	T_SOURCELOC = type_new(TY_STRUCT, intern_c("SourceLoc"));
	Type *sl = &types.v[T_SOURCELOC];
	sl->fields = tfields.n; sl->count = 2;
	TField f1 = {intern_c("file"), T_STR_ID, 0, NONE, 0}, f2 = {intern_c("line"), T_INT_ID, 16, NONE, 0};
	vpush(tfields, f1); vpush(tfields, f2);
	sl = &types.v[T_SOURCELOC];
	sl->size = 24; sl->align = 8; sl->flags = TF_DONE | TF_HOLDS_MEM;
	/* Str { ptr: *u8, len: int }: std/str.pmr declares it, and the checker only verifies the declaration against these */
	Type *st = &types.v[T_STR_ID];
	st->fields = tfields.n; st->count = 2;
	TField g1 = {intern_c("ptr"), type_ptr(T_U8_ID, 0), 0, NONE, 1}, g2 = {intern_c("len"), T_INT_ID, 8, NONE, 1};   /* private: only std/str.pmr builds or opens a Str */
	vpush(tfields, g1); vpush(tfields, g2);
	/* String { ptr: *mut u8, len: int, cap: int }, private like Str's: std/string.pmr declares it */
	Type *sg = &types.v[T_STRING_ID];
	sg->fields = tfields.n; sg->count = 3;
	TField h1 = {intern_c("ptr"), type_ptr(T_U8_ID, 1), 0, NONE, 1}, h2 = {intern_c("len"), T_INT_ID, 8, NONE, 1}, h3 = {intern_c("cap"), T_INT_ID, 16, NONE, 1};
	vpush(tfields, h1); vpush(tfields, h2); vpush(tfields, h3);
}

int type_is_int(TypeId t) { int k = types.v[t].kind; return k >= TY_I8 && k <= TY_U64; }
int type_is_float(TypeId t) { int k = types.v[t].kind; return k == TY_F32 || k == TY_F64; }
int type_is_num(TypeId t) { return type_is_int(t) || type_is_float(t); }
int type_is_signed(TypeId t) { int k = types.v[t].kind; return (k >= TY_I8 && k <= TY_I64) || k == TY_F32 || k == TY_F64; }
int type_bits(TypeId t) {
	switch (types.v[t].kind) {
	case TY_I8: case TY_U8: case TY_BOOL: return 8;
	case TY_I16: case TY_U16: return 16;
	case TY_I32: case TY_U32: case TY_F32: return 32;
	default: return 64;
	}
}
int type_is_scalar(TypeId t) {
	int k = types.v[t].kind;
	return k == TY_BOOL || (k >= TY_I8 && k <= TY_F64) || k == TY_PTR || k == TY_MAP || k == TY_HANDLE || k == TY_THREAD || k == TY_CHANNEL || k == TY_FNPTR;
}
int type_is_own(TypeId t) { type_layout(t, NONE); return (types.v[t].flags & TF_OWN) != 0; }
TypeId type_strip_mut(TypeId t) { if (types.v[t].kind == TY_PTR && types.v[t].b) return type_ptr(types.v[t].a, 0); return t; }
int type_payloadless(TypeId t) { type_layout(t, NONE); return types.v[t].kind == TY_UNION && (types.v[t].flags & TF_ENUMLIKE); }

TypeId num_type_of_kw(int nk) {
	/* int uint usize isize i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool */
	static const TypeId map[] = { T_INT_ID, T_U64_ID, T_U64_ID, T_INT_ID, T_I8_ID, T_I16_ID, T_I32_ID, T_INT_ID,
		T_U8_ID, T_U16_ID, T_U32_ID, T_U64_ID, T_F32_ID, T_F64_ID, T_BOOL_ID };
	return map[nk];
}

static u32 align_up(u32 x, u32 a) { return (x + a - 1) / a * a; }

TypeId tfield_type(TypeId st, StrId name, u32 *offset, int *index) {
	Type *t = &types.v[st];
	for (u32 i = 0; i < t->count; i++) {
		TField *f = &tfields.v[t->fields + i];
		if (f->name == name) { if (offset) *offset = f->offset; if (index) *index = (int)i; return f->type; }
	}
	return NONE;
}

int errset_contains(TypeId set, TypeId member) {
	Type *s = &types.v[set];
	if (s->kind != TY_ERRSET) return set == member;
	if (types.v[member].kind == TY_ERRSET) {
		Type *m = &types.v[member];
		for (u32 i = 0; i < m->count; i++) if (!errset_contains(set, tfields.v[m->fields + i].type)) return 0;
		return 1;
	}
	for (u32 i = 0; i < s->count; i++) if (tfields.v[s->fields + i].type == member) return 1;
	return 0;
}

static u16 part_flags(TypeId p) {
	type_layout(p, NONE);
	return types.v[p].flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT);
}

void type_layout(TypeId id, u32 tok) {
	Type *t = &types.v[id];
	if (t->flags & TF_DONE) return;
	if (t->flags & TF_BUSY) {
		if (t->kind == TY_STRUCT || t->kind == TY_UNION) { error_at(tok, "%s contains itself by value: write ?*%s, or an index into an Array(%s)", type_str(id), type_str(id), type_str(id)); type_cycle = 1; }
		return;
	}
	t->flags |= TF_BUSY;
	u32 size = 0, align = 1; u16 fl = 0;
	switch (t->kind) {
	case TY_PTR:
		size = align = 8; fl = TF_HOLDS_MEM | (t->b ? TF_HAS_MUT : 0);
		break;
	case TY_MAP:
		size = align = 8; fl = TF_HOLDS_MEM | (part_flags(t->b) & (TF_OWN | TF_HAS_MUT));
		break;
	case TY_HANDLE: size = align = 8; break;   /* index and generation, packed */
	case TY_FNPTR: size = align = 8; break;    /* a code address: not arena memory, so it holds nothing */
	/* handles to the runtime's records in an arena: a thread must be joined, and neither outlives its arena */
	case TY_THREAD: size = align = 8; fl = TF_OWN | TF_HOLDS_MEM; break;
	case TY_CHANNEL: size = align = 8; fl = TF_HOLDS_MEM; break;
	case TY_POOL: {
		/* elems, gens, free list, len, cap, top, nfree: rt/rt.c's RtPool. Own exactly when the element is. */
		size = 56; align = 8;
		Type *e = &types.v[t->a];
		u16 ef = (e->flags & TF_BUSY) ? (e->flags & TF_DECLOWN ? TF_OWN : 0) : part_flags(t->a);
		fl = TF_HOLDS_MEM | (ef & (TF_OWN | TF_HAS_MUT));
		break;
	}
	case TY_ARRAY: {
		size = 24; align = 8;
		Type *e = &types.v[t->a];
		u16 ef = (e->flags & TF_BUSY) ? (e->flags & TF_DECLOWN ? TF_OWN : 0) : part_flags(t->a);
		fl = TF_HOLDS_MEM | (ef & (TF_OWN | TF_HAS_MUT));
		break;
	}
	case TY_SLICE:
		/* a view: not own whatever the elements are, and it always holds a *mut (its ptr), so a read-only source cannot be laundered into it */
		size = 16; align = 8; fl = TF_HOLDS_MEM | TF_HAS_MUT;
		break;
	case TY_FIXED: {
		/* N elements inline, like a struct of N equal fields */
		u32 ftok = t->fields, n = t->b;
		TypeId et = t->a;
		type_layout(et, tok);
		Type *e = &types.v[et];
		if (e->flags & TF_OWN) error_at(ftok, "%s can't hold own type %s", type_str(id), type_str_bare(et));
		e = &types.v[et];
		if ((u64)e->size * n > ((u64)1 << 30)) error_at(ftok, "%s is too large", type_str(id));
		size = (u32)((u64)e->size * n > ((u64)1 << 30) ? 0 : e->size * n); align = e->align ? e->align : 1;
		fl = e->flags & (TF_HOLDS_MEM | TF_HAS_MUT);
		t = &types.v[id];
		break;
	}
	case TY_OPT: {
		type_layout(t->a, tok);
		Type *in = &types.v[t->a];
		u32 a = in->align > 4 ? in->align : 4;
		t = &types.v[id];
		t->payload_off = align_up(4, in->align ? in->align : 1);
		size = align_up(t->payload_off + in->size, a); align = a;
		fl = in->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT);
		break;
	}
	case TY_RESULT: {
		type_layout(t->a, tok); type_layout(t->b, tok);
		Type *o = &types.v[t->a], *e = &types.v[t->b];
		u32 pa = o->align > e->align ? o->align : e->align; if (!pa) pa = 1;
		u32 ps = o->size > e->size ? o->size : e->size;
		u32 a = pa > 4 ? pa : 4;
		u16 f2 = (o->flags | e->flags) & (TF_HOLDS_MEM | TF_HAS_MUT);
		t = &types.v[id];
		t->payload_off = align_up(4, pa);
		size = align_up(t->payload_off + ps, a); align = a;
		fl = TF_OWN | f2;
		break;
	}
	case TY_STRUCT: {
		int packed = (t->flags & TF_PACKED) != 0;
		u32 off = 0;
		for (u32 i = 0; i < t->count; i++) {
			TField *f = &tfields.v[types.v[id].fields + i];
			type_layout(f->type, f->tok);
			Type *ft = &types.v[f->type];
			if (ft->kind == TY_NOTHING || ft->kind == TY_NEVER) error_at(f->tok, "a field cannot be %s", type_str(f->type));
			u32 fa = packed ? 1 : (ft->align ? ft->align : 1);
			off = align_up(off, fa);
			tfields.v[types.v[id].fields + i].offset = off;
			off += ft->size;
			if (fa > align) align = fa;
			fl |= ft->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT);
			/* an instance of a generic struct is own when its fields are: Pool(T) is own exactly when T is */
			if ((ft->flags & TF_OWN) && !(types.v[id].flags & TF_DECLOWN) && !(types.v[id].flags & TF_VARIANT) && types.v[id].targs == NONE)
				error_at(f->tok, "own field in plain struct, declare own struct %s", type_str(id));
		}
		t = &types.v[id];
		size = align_up(off, align);
		if (t->flags & TF_DECLOWN) fl |= TF_OWN;
		break;
	}
	case TY_UNION: case TY_ERRSET: {
		u32 ps = 0, pa = 1; int enumlike = 1;
		for (u32 i = 0; i < t->count; i++) {
			TField *f = &tfields.v[types.v[id].fields + i];
			type_layout(f->type, f->tok);
			Type *ft = &types.v[f->type];
			if (ft->size > ps) ps = ft->size;
			if (ft->align > pa) pa = ft->align;
			if (ft->size) enumlike = 0;
			fl |= ft->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT);
		}
		t = &types.v[id];
		if ((fl & TF_OWN) && !(t->flags & TF_DECLOWN) && t->kind == TY_UNION)
			error_at(tok != NONE ? tok : (t->decl != NONE ? decls.v[t->decl].tok : NONE), "own payload in plain enum, declare own enum %s", type_str(id));
		if (t->flags & TF_DECLOWN) fl |= TF_OWN;
		u32 a = pa > 4 ? pa : 4;
		t->payload_off = align_up(4, pa);
		size = align_up(t->payload_off + ps, a); align = a;
		if (enumlike && t->kind == TY_UNION) fl |= TF_ENUMLIKE;
		break;
	}
	case TY_BLOCK: size = 0; align = 1; break;
	default: break;
	}
	t = &types.v[id];
	t->size = size; t->align = align;
	t->flags = (uint16_t)((t->flags & ~TF_BUSY) | fl | TF_DONE);
}

/* a type as it is written: an own struct, enum or error carries its own prefix. type_str_bare leaves the
   prefix off the outermost name, for a message that says the type is own and then shows the fix */
static const char *type_str_in(TypeId id, int prefix);
const char *type_str(TypeId id) { return type_str_in(id, 1); }
const char *type_str_bare(TypeId id) { return type_str_in(id, 0); }
static const char *type_str_in(TypeId id, int prefix) {
	static __thread char bufs[8][256]; static __thread int bi;
	char *b = bufs[bi++ & 7];
	Type *t = &types.v[id];
	const char *own = prefix && ((t->flags & TF_DECLOWN) || t->kind == TY_THREAD) ? "own " : "";
	switch (t->kind) {
	case TY_PTR:
		if (types.v[t->a].kind == TY_SLICE) { snprintf(b, 256, "*%s[%s]", t->b ? "mut " : "", type_str(types.v[t->a].a)); return b; }   /* the sugar: *[T] */
		snprintf(b, 256, "*%s%s", t->b ? "mut " : "", type_str(t->a)); return b;
	case TY_ARRAY: snprintf(b, 256, "Array(%s)", type_str(t->a)); return b;
	case TY_SLICE: snprintf(b, 256, "Slice(%s)", type_str(t->a)); return b;
	case TY_FIXED: snprintf(b, 256, "[%u]%s", t->b, type_str(t->a)); return b;
	case TY_POOL: snprintf(b, 256, "Pool(%s)", type_str(t->a)); return b;
	case TY_HANDLE: snprintf(b, 256, "Handle(%s)", type_str(t->a)); return b;
	case TY_THREAD: snprintf(b, 256, "%sThread(%s)", own, type_str(t->a)); return b;
	case TY_CHANNEL: snprintf(b, 256, "Channel(%s)", type_str(t->a)); return b;
	case TY_MAP: snprintf(b, 256, "Map(%s, %s)", type_str(t->a), type_str(t->b)); return b;
	case TY_OPT: snprintf(b, 256, "?%s", type_str(t->a)); return b;  /* Maybe(T) prints as ?T */
	case TY_RESULT: snprintf(b, 256, "%s or %s", type_str(t->a), type_str(t->b)); return b;  /* the short form of Result(T, E) */
	case TY_BLOCK: return "#block";
	case TY_FNPTR: {
		int l = snprintf(b, 256, "*fn(");
		for (u32 i = 0; i < t->count && l < 200; i++) {
			TField f = tfields.v[t->fields + i];
			l += snprintf(b + l, 256 - (size_t)l, "%s%s%s", i ? ", " : "", f.offset == 1 ? "own " : f.offset == 2 ? "mut " : "", type_str(f.type));
		}
		if (t->b != T_NOTHING_ID) snprintf(b + l, 256 - (size_t)l, ") -> %s", type_str(t->b));
		else snprintf(b + l, 256 - (size_t)l, ")");
		return b;
	}
	case TY_TPARAM: snprintf(b, 256, "T%u", t->a); return b;
	case TY_STRUCT:
		if (t->flags & TF_VARIANT) { snprintf(b, 256, "%s.%s", type_str_bare(t->a), str_of(t->name)); return b; }
		/* fallthrough */
	default:
		if (t->targs != NONE) {
			/* an instance: its name and its type arguments */
			int l = snprintf(b, 256, "%s%s(", own, str_of(t->name));
			u32 n = extra.v[t->targs];
			for (u32 i = 0; i < n && l < 240; i++) l += snprintf(b + l, 256 - (size_t)l, "%s%s", i ? ", " : "", type_str(extra.v[t->targs + 1 + i]));
			snprintf(b + l, 256 - (size_t)l, ")");
			return b;
		}
		if (t->name != NONE) { if (!*own) return str_of(t->name); snprintf(b, 256, "own %s", str_of(t->name)); return b; }
		return "struct {...}";
	}
}

void types_reset(void) {
	types.n = 0; tfields.n = 0; decls.n = 0; sparams.n = 0; sigs.n = 0;
	if (ttab) memset(ttab, 0xff, ttab_cap * sizeof *ttab);
	ttab_n = 0; type_cycle = 0;
	array_decl = slice_decl = map_decl = string_decl = pool_decl = handle_decl = thread_decl = channel_decl = NONE;
	types_init();
}
