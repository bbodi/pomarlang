/* The type table: interning of structural types, layout, and the flags the
 * checker leans on (own, holds memory, contains *mut). */
#include "sema.h"

VecType types;
VecTField tfields;
VecDecl decls;
VecSigParam sparams;
VecSig sigs;
TypeId sourceloc_type;
TypeId ordering_type;
int type_cycle;

/* ---- interning: a structural type exists once, found by (kind, a, b) ---- */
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

/* ---- the structural types ---- */
TypeId type_ptr(TypeId to, int mut) { return intern_type(TY_PTR, to, mut ? 1 : 0); }
TypeId type_ptr_bit(TypeId to, u32 index) { return intern_type(TY_PTR, to, 2 + index); }
u32 array_decl = NONE, slice_decl = NONE, map_decl = NONE, string_decl = NONE, thread_decl = NONE, channel_decl = NONE;
/* every Array[T] and Map[K, V] is the type the prelude's generic struct declares: dot-calls and field
   visibility find the prelude module through decl */
TypeId type_array(TypeId elem) {
	TypeId t = intern_type(TY_ARRAY, elem, 0);
	if (types.v[t].decl == NONE) types.v[t].decl = array_decl;
	return t;
}
TypeId type_slice(TypeId elem, u32 mut) {
	TypeId t = intern_type(TY_SLICE, elem, mut);
	if (types.v[t].decl == NONE) types.v[t].decl = slice_decl;
	return t;
}
TypeId unchecked_slice_inner(TypeId t) {
	if (t == NONE) return NONE;
	Type *ty = &types.v[t];
	if (ty->kind != TY_STRUCT || ty->decl == NONE || ty->count != 1 || ty->targs == NONE) return NONE;
	Decl *d = &decls.v[ty->decl];
	if (d->mod != prelude_array_mod || strcmp(str_of(d->name), "UncheckedSlice")) return NONE;
	TypeId st = tfields.v[ty->fields].type;
	return TK(st) == TY_SLICE ? st : NONE;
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

/* Array[T] is { ptr: *mut T, len: int, cap: int } and a Map is { handle: *mut u8 }, all private (the layouts
   the runtime and gen use). Seeded on first need, with the type arguments recorded like an instance's. */
void type_seed_fields(TypeId t) {
	if (types.v[t].count || (TK(t) != TY_ARRAY && TK(t) != TY_MAP && TK(t) != TY_SLICE)) return;
	if (TK(t) == TY_SLICE) {
		/* Slice[T, m] is { ptr: *m T, len: int }, both public: they read and write like any struct's fields */
		TypeId a = types.v[t].a;
		u32 first = tfields.n;
		TField f0 = {intern_c("ptr"), type_ptr(a, types.v[t].b == 1), 0, NONE, 0}, f1 = {intern_c("len"), TYPE_INT, 8, NONE, 0};
		vpush(tfields, f0); vpush(tfields, f1);
		types.v[t].fields = first; types.v[t].count = 2;
		types.v[t].targs = extra.n;
		vpush(extra, 1); vpush(extra, a);
		return;
	}
	int arr = TK(t) == TY_ARRAY;
	TypeId a = types.v[t].a, b = types.v[t].b;
	TypeId pt = type_ptr(arr ? a : TYPE_U8, 1);
	u32 first = tfields.n;
	TField f0 = {intern_c(arr ? "ptr" : "handle"), pt, 0, NONE, 1};
	vpush(tfields, f0);
	if (arr) {
		TField f1 = {intern_c("len"), TYPE_INT, 8, NONE, 1}, f2 = {intern_c("cap"), TYPE_INT, 16, NONE, 1};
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

/* ---- the fixed types, created first ---- */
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
	fixed(TY_STR, "Str", 16); types.v[TYPE_STR].align = 8; types.v[TYPE_STR].flags |= TF_HOLDS_MEM;
	fixed(TY_STRING, "String", 24); types.v[TYPE_STRING].align = 8; types.v[TYPE_STRING].flags |= TF_HOLDS_MEM;
	fixed(TY_TEXT, "#text", 0);
	fixed(TY_BIT, "ro", 0); fixed(TY_BIT, "mut", 0); types.v[TYPE_BITRO].a = 0; types.v[TYPE_BITMUT].a = 1;   /* a: the bit a Slice[T, m] takes */
	fixed(TY_STRUCT, "NoCopy", 0); types.v[TYPE_NOCOPY].flags |= TF_NOCOPY;
	/* SourceCodeLocation is declared in std/core.pmr; the checker finds it once the types are laid out */
	sourceloc_type = TYPE_BAD;
	ordering_type = TYPE_BAD;
	/* Str { ptr: *u8, len: int }: std/str.pmr declares it, and the checker only verifies the declaration against these */
	Type *st = &types.v[TYPE_STR];
	st->fields = tfields.n; st->count = 2;
	/* private: only std/str.pmr builds or opens a Str */
	TField g1 = {intern_c("ptr"), type_ptr(TYPE_U8, 0), 0, NONE, 1}, g2 = {intern_c("len"), TYPE_INT, 8, NONE, 1};
	vpush(tfields, g1); vpush(tfields, g2);
	/* String { ptr: *mut u8, len: int, cap: int }, private like Str's: std/string.pmr declares it */
	Type *sg = &types.v[TYPE_STRING];
	sg->fields = tfields.n; sg->count = 3;
	TField h1 = {intern_c("ptr"), type_ptr(TYPE_U8, 1), 0, NONE, 1}, h2 = {intern_c("len"), TYPE_INT, 8, NONE, 1},
		h3 = {intern_c("cap"), TYPE_INT, 16, NONE, 1};
	vpush(tfields, h1); vpush(tfields, h2); vpush(tfields, h3);
}

/* ---- questions about a type ---- */
int type_is_int(TypeId t) { int k = TK(t); return k >= TY_I8 && k <= TY_U64; }
int type_is_float(TypeId t) { int k = TK(t); return k == TY_F32 || k == TY_F64; }
int type_is_num(TypeId t) { return type_is_int(t) || type_is_float(t); }
int type_is_signed(TypeId t) { int k = TK(t); return (k >= TY_I8 && k <= TY_I64) || k == TY_F32 || k == TY_F64; }
int type_bits(TypeId t) {
	switch (TK(t)) {
	case TY_I8: case TY_U8: case TY_BOOL: return 8;
	case TY_I16: case TY_U16: return 16;
	case TY_I32: case TY_U32: case TY_F32: return 32;
	default: return 64;
	}
}
/* ?*T and ?*fn are the pointer itself: none is the null pointer, so they are as wide as a pointer and as C's */
int type_opt_niche(TypeId t) {
	if (TK(t) != TY_OPT) return 0;
	int k = TK(types.v[t].a);
	return k == TY_PTR || k == TY_FNPTR;
}
int type_is_scalar(TypeId t) {
	int k = TK(t);
	if (k == TY_OPT) return type_opt_niche(t);
	return k == TY_BOOL || (k >= TY_I8 && k <= TY_F64) || k == TY_PTR || k == TY_MAP || k == TY_THREAD || k == TY_CHANNEL || k == TY_FNPTR;
}
int type_is_own(TypeId t) { type_layout(t, NONE); return (types.v[t].flags & TF_OWN) != 0; }
int type_is_nocopy(TypeId t) { type_layout(t, NONE); return (types.v[t].flags & TF_NOCOPY) != 0; }
TypeId type_strip_mut(TypeId t) { if (TK(t) == TY_PTR && types.v[t].b) return type_ptr(types.v[t].a, 0); return t; }
/* the bytes of a type's tag: an enum's is the smallest that counts its variants; an error set's tags are
 * the program's, four bytes; ?T and T | E have two tags, one byte */
u32 type_tag_size(TypeId t) {
	int k = TK(t);
	return k == TY_OPT || k == TY_RESULT || (k == TY_ENUM && types.v[t].count <= 256) ? 1 : 4;
}
int type_payloadless(TypeId t) { type_layout(t, NONE); return TK(t) == TY_ENUM && (types.v[t].flags & TF_ENUMLIKE); }

TypeId num_type_of_kw(int nk) {
	/* int uint usize isize i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool */
	static const TypeId map[] = { TYPE_INT, TYPE_U64, TYPE_U64, TYPE_INT, TYPE_I8, TYPE_I16, TYPE_I32, TYPE_INT,
		TYPE_U8, TYPE_U16, TYPE_U32, TYPE_U64, TYPE_F32, TYPE_F64, TYPE_BOOL };
	return map[nk];
}

static u64 align_up(u64 x, u32 a) { return (x + a - 1) & ~((u64)a - 1); }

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
	if (TK(member) == TY_ERRSET) {
		Type *m = &types.v[member];
		for (u32 i = 0; i < m->count; i++) if (!errset_contains(set, tfields.v[m->fields + i].type)) return 0;
		return 1;
	}
	for (u32 i = 0; i < s->count; i++) if (tfields.v[s->fields + i].type == member) return 1;
	return 0;
}

/* ---- layout: size, align and flags, from a type's parts ---- */
static u16 part_flags(TypeId p) {
	type_layout(p, NONE);
	return types.v[p].flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);
}

void type_layout_slow(TypeId id, u32 tok) {
	Type *t = &types.v[id];
	if (t->flags & TF_DONE) return;
	if (t->flags & TF_UNFILLED) {
		/* its size would freeze at what the missing fields add up to: a compiler bug, reported, and the layout left for later */
		error_at(tok != NONE || t->decl == NONE ? tok : decls.v[t->decl].tok, "internal error: %s is laid out before its fields are resolved", type_str(id));
		return;
	}
	if (t->flags & TF_BUSY) {
		if (t->kind == TY_STRUCT || t->kind == TY_ENUM) {
			error_at(tok, "%s contains itself by value: write ?*%s, or an index into an Array[%s]", type_str(id), type_str(id), type_str(id));
			type_cycle = 1;
		}
		return;
	}
	/* a wrapper lays out what it holds first. A type that holds this wrapper back reads its size, so it must not
	   find it busy with no size yet: enum Node { Kids: Array[Node] } would count the Array as 0 bytes, and
	   struct Inner { again: ?Inner } would go unreported when ?Inner was met first */
	if (t->kind == TY_ARRAY || t->kind == TY_MAP || t->kind == TY_CHANNEL || t->kind == TY_OPT || t->kind == TY_RESULT || t->kind == TY_FIXED) {
		int by_value = t->kind == TY_OPT || t->kind == TY_RESULT || t->kind == TY_FIXED;
		TypeId held[2] = { t->kind == TY_MAP ? t->b : t->a, t->kind == TY_RESULT ? t->b : NONE };
		for (int i = 0; i < 2 && held[i] != NONE; i++) {
			if (types.v[held[i]].flags & (TF_BUSY | TF_DONE)) continue;
			type_layout(held[i], by_value ? tok : NONE);
			t = &types.v[id];
			if (t->flags & TF_DONE) return;
		}
	}
	t->flags |= TF_BUSY;
	u64 size = 0; u32 align = 1; u16 fl = 0;
	switch (t->kind) {
	case TY_PTR:
		size = align = 8; fl = TF_HOLDS_MEM | (t->b ? TF_HAS_MUT : 0);
		break;
	case TY_MAP: {
		size = align = 8;
		Type *v = &types.v[t->b];
		u16 vf = (v->flags & TF_BUSY) ? (v->flags & TF_DECLOWN ? TF_OWN : 0) : part_flags(t->b);
		fl = TF_HOLDS_MEM | (vf & (TF_OWN | TF_HAS_MUT));
		break;
	}
	case TY_TEXT: size = 0; align = 1; break;
	case TY_FNPTR: size = align = 8; break;    /* a code address: not arena memory, so it holds nothing */
	/* handles to the runtime's records in an arena: a thread must be joined, and neither outlives its arena */
	case TY_THREAD: size = align = 8; fl = TF_OWN | TF_HOLDS_MEM; break;
	case TY_CHANNEL: {
		/* own by its messages, as an Array is by its elements: the queue may hold some */
		size = align = 8;
		Type *m = &types.v[t->a];
		u16 mf = (m->flags & TF_BUSY) ? (m->flags & TF_DECLOWN ? TF_OWN : 0) : part_flags(t->a);
		fl = TF_HOLDS_MEM | (mf & TF_OWN);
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
		/* a view: not own whatever the elements are; Slice[T, mut] holds a *mut (its ptr), so a read-only source cannot be laundered into one */
		size = 16; align = 8; fl = TF_HOLDS_MEM | (t->b == 1 ? TF_HAS_MUT : 0);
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
		fl = e->flags & (TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);
		t = &types.v[id];
		break;
	}
	case TY_OPT: {
		type_layout(t->a, tok);
		Type *in = &types.v[t->a];
		u32 a = in->align ? in->align : 1;
		t = &types.v[id];
		t->payload_off = type_opt_niche(id) ? 0 : align_up(1, a);
		size = align_up((u64)t->payload_off + in->size, a); align = a;
		fl = in->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);
		break;
	}
	case TY_RESULT: {
		type_layout(t->a, tok); type_layout(t->b, tok);
		Type *o = &types.v[t->a], *e = &types.v[t->b];
		u32 pa = o->align > e->align ? o->align : e->align; if (!pa) pa = 1;
		u32 ps = o->size > e->size ? o->size : e->size;
		u32 a = pa;
		t = &types.v[id];
		t->payload_off = align_up(1, pa);
		size = align_up((u64)t->payload_off + ps, a); align = a;
		fl = (o->flags | e->flags) & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);   /* own by what it holds, as ?T is */
		break;
	}
	case TY_STRUCT: {
		int packed = (t->flags & TF_PACKED) != 0;
		u64 off = 0;
		for (u32 i = 0; i < t->count; i++) {
			TField *f = &tfields.v[types.v[id].fields + i];
			type_layout(f->type, f->tok);
			Type *ft = &types.v[f->type];
			if (ft->kind == TY_NOTHING || ft->kind == TY_NEVER) error_at(f->tok, "a field cannot be %s", type_str(f->type));
			u32 fa = packed ? 1 : (ft->align ? ft->align : 1);
			off = align_up(off, fa);
			tfields.v[types.v[id].fields + i].offset = off <= UINT32_MAX ? (u32)off : 0;
			off += ft->size;
			if (fa > align) align = fa;
			fl |= ft->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);
			/* an instance of a generic struct is own when its fields are: Box[T] is own exactly when T is */
			if ((ft->flags & TF_OWN) && !(types.v[id].flags & TF_DECLOWN) && !(types.v[id].flags & TF_VARIANT) && types.v[id].targs == NONE)
				error_at(f->tok, "own field in plain struct, declare own struct %s", type_str(id));
		}
		t = &types.v[id];
		size = align_up(off, align);
		if (t->flags & TF_DECLOWN) fl |= TF_OWN;
		if ((fl & TF_OWN) && (fl & TF_NOCOPY) && !(t->flags & TF_VARIANT))
			error_at(tok != NONE ? tok : (t->decl != NONE ? decls.v[t->decl].tok : NONE),
				"own type %s cannot hold a non-copyable field: own values are consumed by value", type_str_bare(id));
		/* If a recursive Array[Self]/Map[K, Self] finished while Self was TF_BUSY, propagate TF_HAS_MUT now. */
		if (fl & TF_HAS_MUT) {
			for (u32 i = 0; i < t->count; i++) {
				TypeId ft = tfields.v[t->fields + i].type;
				if ((types.v[ft].kind == TY_ARRAY && types.v[ft].a == id) || (types.v[ft].kind == TY_MAP && types.v[ft].b == id))
					types.v[ft].flags |= TF_HAS_MUT;
			}
		}
		break;
	}
	case TY_ENUM: case TY_ERRSET: {
		u32 ps = 0, pa = 1; int enumlike = 1;
		for (u32 i = 0; i < t->count; i++) {
			TField *f = &tfields.v[types.v[id].fields + i];
			type_layout(f->type, f->tok);
			Type *ft = &types.v[f->type];
			if (ft->size > ps) ps = ft->size;
			if (ft->align > pa) pa = ft->align;
			if (ft->size || (ft->flags & TF_NOCOPY)) enumlike = 0;
			fl |= ft->flags & (TF_OWN | TF_HOLDS_MEM | TF_HAS_MUT | TF_NOCOPY);
		}
		t = &types.v[id];
		if ((fl & TF_OWN) && !(t->flags & TF_DECLOWN) && t->kind == TY_ENUM)
			error_at(tok != NONE ? tok : (t->decl != NONE ? decls.v[t->decl].tok : NONE), "own payload in plain enum, declare own enum %s", type_str(id));
		if (t->flags & TF_DECLOWN) fl |= TF_OWN;
		if ((fl & TF_OWN) && (fl & TF_NOCOPY) && t->kind == TY_ENUM)
			error_at(tok != NONE ? tok : (t->decl != NONE ? decls.v[t->decl].tok : NONE),
				"own type %s cannot hold a non-copyable payload: own values are consumed by value", type_str_bare(id));
		u32 tw = type_tag_size(id);
		u32 a = pa > tw ? pa : tw;
		t->payload_off = align_up(tw, pa);
		size = align_up((u64)t->payload_off + ps, a); align = a;
		if (enumlike && t->kind == TY_ENUM) fl |= TF_ENUMLIKE;
		break;
	}
	case TY_BLOCK: size = 0; align = 1; break;
	default: break;
	}
	t = &types.v[id];
	if (size > UINT32_MAX) {
		error_at(tok != NONE || t->decl == NONE ? tok : decls.v[t->decl].tok, "%s is too large", type_str(id));
		size = 0;
	}
	t->size = (u32)size; t->align = align;
	t->flags = (u16)((t->flags & ~TF_BUSY) | fl | TF_DONE);
}

/* ---- a type's name, for messages ---- */
/* a type as it is written: an own struct, enum or error carries its own prefix. type_str_bare leaves the
   prefix off the outermost name, for a message that says the type is own and then shows the fix */
static const char *type_str_in(TypeId id, int prefix);
const char *type_str(TypeId id) { return type_str_in(id, 1); }
const char *type_str_bare(TypeId id) { return type_str_in(id, 0); }

/* appends to a 256-byte buffer, cutting off what does not fit */
static void ts_put(char *b, int *l, const char *s) {
	while (*s && *l < 255) b[(*l)++] = *s++;
	b[*l] = 0;
}

static void ts_write(char *b, int *l, TypeId id, int prefix);
/* type_str_pair: the declared types written so far, to see two of one name; then each is written with its module, pg::Rows */
static __thread u32 ts_seen[16];
static __thread int ts_nseen = -1, ts_same_name, ts_qualify;

/* name[inner] */
static void ts_wrap(char *b, int *l, const char *name, TypeId inner) {
	ts_put(b, l, name); ts_put(b, l, "["); ts_write(b, l, inner, 1); ts_put(b, l, "]");
}

/* nested types go into the caller's buffer: each taking a slot of type_str's ring would let a long type
   overwrite the other types of its own message */
static void ts_write(char *b, int *l, TypeId id, int prefix);
/* the inner type of ?, * and [N]: a T | E takes parentheses there, ?(T | E), as it is written */
static void ts_inner(char *b, int *l, TypeId id, int prefix) {
	int group = TK(id) == TY_RESULT || (TK(id) == TY_ERRSET && types.v[id].decl == NONE);
	if (group) ts_put(b, l, "(");
	ts_write(b, l, id, prefix);
	if (group) ts_put(b, l, ")");
}
static void ts_write(char *b, int *l, TypeId id, int prefix) {
	Type *t = &types.v[id];
	char num[16];
	if (prefix && ((t->flags & TF_DECLOWN) || t->kind == TY_THREAD)) ts_put(b, l, "own ");
	if (t->kind == TY_ERRSET && t->decl == NONE) {
		for (u32 i = 0; i < t->count; i++) {
			if (i) ts_put(b, l, " | ");
			ts_write(b, l, tfields.v[t->fields + i].type, 1);
		}
		return;
	}
	switch (t->kind) {
	case TY_PTR:
		ts_put(b, l, t->b >= 2 ? "*? " : t->b ? "*mut " : "*");   /* *?: a mutability parameter not bound yet */
		ts_inner(b, l, t->a, 0);   /* *File: a pointer does not own, the word is not written */
		return;
	case TY_ARRAY: ts_wrap(b, l, "Array", t->a); return;
	case TY_SLICE:
		ts_put(b, l, "Slice["); ts_write(b, l, t->a, 1);
		if (t->b) ts_put(b, l, t->b >= 2 ? ", ?" : ", mut");
		ts_put(b, l, "]");
		return;
	case TY_FIXED:
		snprintf(num, sizeof num, "[%u]", t->b);
		ts_put(b, l, num); ts_inner(b, l, t->a, 1);
		return;
	case TY_THREAD: ts_wrap(b, l, "Thread", t->a); return;
	case TY_CHANNEL: ts_wrap(b, l, "Channel", t->a); return;
	case TY_MAP:
		ts_put(b, l, "Map["); ts_write(b, l, t->a, 1); ts_put(b, l, ", "); ts_write(b, l, t->b, 1); ts_put(b, l, "]");
		return;
	case TY_OPT: ts_put(b, l, "?"); ts_inner(b, l, t->a, 1); return;  /* Maybe[T] prints as ?T */
	case TY_RESULT: ts_inner(b, l, t->a, 1); ts_put(b, l, " | "); ts_write(b, l, t->b, 1); return;
	case TY_TEXT: ts_put(b, l, "#text"); return;
	case TY_BLOCK: ts_put(b, l, "#block"); return;
	case TY_FNPTR:
		switch (t->flags & (TF_ALLOC | TF_UNSAFE)) {
		case TF_ALLOC | TF_UNSAFE: ts_put(b, l, "*#alloc #unsafe fn("); break;
		case TF_ALLOC: ts_put(b, l, "*#alloc fn("); break;
		case TF_UNSAFE: ts_put(b, l, "*#unsafe fn("); break;
		default: ts_put(b, l, "*fn(");
		}
		for (u32 i = 0; i < t->count; i++) {
			TField f = tfields.v[t->fields + i];
			if (i) ts_put(b, l, ", ");
			if (f.offset == 2) ts_put(b, l, "mut ");   /* own is on the type, which writes it itself */
			ts_write(b, l, f.type, 1);
		}
		ts_put(b, l, ")");
		if (t->b != TYPE_NOTHING) { ts_put(b, l, " -> "); ts_write(b, l, t->b, 1); }
		return;
	case TY_TPARAM:
		snprintf(num, sizeof num, "T%u", t->a);
		ts_put(b, l, num);
		return;
	case TY_STRUCT:
		if (t->flags & TF_VARIANT) { ts_write(b, l, t->a, 0); ts_put(b, l, "."); ts_put(b, l, str_of(t->name)); return; }
		/* fallthrough */
	default:
		if (ts_nseen >= 0 && t->decl < decls.n && decls.v[t->decl].kind == D_TYPE) {
			for (int i = 0; i < ts_nseen; i++)
				if (ts_seen[i] != t->decl && decls.v[ts_seen[i]].name == decls.v[t->decl].name) ts_same_name = 1;
			if (ts_nseen < 16) ts_seen[ts_nseen++] = t->decl;
			if (ts_qualify) { ts_put(b, l, str_of(mods.v[decls.v[t->decl].mod].name)); ts_put(b, l, "::"); }
		}
		if (t->targs != NONE) {
			/* an instance: its name and its type arguments */
			ts_put(b, l, str_of(t->name)); ts_put(b, l, "[");
			u32 n = extra.v[t->targs];
			for (u32 i = 0; i < n; i++) {
				if (i) ts_put(b, l, ", ");
				ts_write(b, l, extra.v[t->targs + 1 + i], 1);
			}
			ts_put(b, l, "]");
			return;
		}
		ts_put(b, l, t->name != NONE ? str_of(t->name) : "struct {...}");
		return;
	}
}

static const char *type_str_in(TypeId id, int prefix) {
	static __thread char bufs[8][256]; static __thread int bi;
	char *b = bufs[bi++ & 7];
	int l = 0;
	b[0] = 0;
	ts_write(b, &l, id, prefix);
	return b;
}

/* two types for one message. Types of two modules may share a name; then every declared type is written with
   its module, since "expected Pending, found Pending" says nothing */
void type_str_pair(TypeId a, TypeId b, const char **sa, const char **sb) {
	ts_nseen = 0; ts_same_name = 0;
	*sa = type_str(a); *sb = type_str(b);
	if (ts_same_name) {
		ts_qualify = 1;
		*sa = type_str(a); *sb = type_str(b);
		ts_qualify = 0;
	}
	ts_nseen = -1;
}

void types_reset(void) {
	types.n = 0; tfields.n = 0; decls.n = 0; sparams.n = 0; sigs.n = 0;
	if (ttab) memset(ttab, 0xff, ttab_cap * sizeof *ttab);
	ttab_n = 0; type_cycle = 0;
	array_decl = slice_decl = map_decl = string_decl = thread_decl = channel_decl = NONE;
	types_init();
}
