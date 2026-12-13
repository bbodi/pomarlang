/* Scoped proofs about integer places in the current procedure. */
enum { PK_NONE, PK_DECL, PK_FIELD };
typedef struct { u8 kind; u32 decl, off; } PlaceKey;
typedef PlaceKey LenKey;
enum { RF_NONNEG = 1, RF_LT_ANY = 2, RF_GT_ANY = 4, RF_LT_LEN = 8 };
typedef struct {
	PlaceKey key;
	u8 flags;
	LenKey len_key;
	i64 upper_const;
} RangeFact;
static __thread VEC(RangeFact) rfacts;
static TypeId vtype(u32 n);

static int range_plain(u32 n) {
	return n != NONE && !(NF(n) & F_DUMP) && !(node_cfl[n] & (C_CAPTURE | C_CONV | C_NARROW | C_FOLD));
}

static u32 range_base(u32 n) {
	while (range_plain(n) && NK(n) == N_MARK) n = NA(n);
	return range_plain(n) ? n : NONE;
}

static u32 range_decl(u32 n) {
	if (n == NONE || (NK(n) != N_IDENT && NK(n) != N_QUAL)) return NONE;
	u32 d = node_ref[n];
	return d < decls.n && (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_PARAM) ? d : NONE;
}

static PlaceKey range_place(u32 n) {
	PlaceKey k = {0};
	n = range_base(n);
	if (n == NONE) return k;
	int field = NK(n) == N_FIELDX && (node_cfl[n] & C_AUTODEREF);
	u32 d = range_decl(field ? range_base(NA(n)) : n);
	if (d == NONE || (field && TK(decls.v[d].type) != TY_PTR)) return k;
	k.kind = field ? PK_FIELD : PK_DECL;
	k.decl = d;
	k.off = field ? field_off(n) : 0;
	return k;
}

static PlaceKey place_key_of(u32 n) {
	PlaceKey k = range_place(n);
	if (!k.kind || node_type[n] == NONE || !type_is_int(node_type[n]) || !range_unaliased(k.decl)) return (PlaceKey){0};
	return k;
}

static u32 range_builtin_arg(u32 n, int bi) {
	if (range_plain(n) && (NK(n) == N_CALL || NK(n) == N_DOTCALL) &&
		(node_cfl[n] & C_BUILTIN) && node_ref[n] == (u32)bi && node_aux[n] != NONE)
		return extra.v[node_aux[n] + 1];
	return NONE;
}

static LenKey len_key_of_container(u32 n) {
	n = range_base(n);
	u32 arg = range_builtin_arg(n, BI_STR_AS_BYTES);
	if (arg != NONE) n = range_base(arg);
	if (n == NONE) return (LenKey){0};
	switch (TK(node_type[n])) {
	case TY_STR: case TY_SLICE: case TY_ARRAY: case TY_STRING: case TY_FIXED: return range_place(n);
	default: return (LenKey){0};
	}
}

static LenKey len_key_of_len_expr(u32 n) {
	return len_key_of_container(range_builtin_arg(n, BI_LEN));
}

static int len_stable(LenKey k) {
	if (k.kind != PK_DECL) return 0;
	Decl *d = &decls.v[k.decl];
	return TK(d->type) == TY_FIXED || ((d->flags & DF_RO) && range_unaliased(k.decl) &&
		(TK(d->type) == TY_STR || TK(d->type) == TY_SLICE));
}

static int integer_constant(u32 n, i64 *value) {
	if (n == NONE || (NF(n) & F_DUMP) || (node_cfl[n] & (C_CAPTURE | C_CONV | C_NARROW)) ||
		node_type[n] == NONE || !type_is_int(node_type[n])) return 0;
	u64 v;
	if (node_cfl[n] & C_FOLD) v = nums.v[node_aux[n]];
	else if (NK(n) == N_INT) v = nums.v[NA(n)];
	else return 0;
	int bits = type_bits(node_type[n]);
	if (bits < 64) {
		u64 sign = (u64)1 << (bits - 1);
		v &= sign * 2 - 1;
		if (type_is_signed(node_type[n]) && (v & sign)) v |= ~(sign * 2 - 1);
	}
	if (!type_is_signed(node_type[n]) && v > INT64_MAX) return 0;
	*value = (i64)v;
	return 1;
}

/* Return the original integer type only for a value-preserving widening. */
static TypeId widened_from(u32 n, TypeId to) {
	if (n == NONE || (NF(n) & F_DUMP) || (node_cfl[n] & (C_CAPTURE | C_NARROW)) || vtype(n) != to) return NONE;
	TypeId from;
	if (node_cfl[n] & C_CONV) from = node_type[n];
	else if (NK(n) == N_CAST && (NX(n) == CAST_PLAIN || NX(n) == CAST_CHECKED)) from = vtype(NB(n));
	else return NONE;
	return from != NONE && type_is_int(from) && type_is_int(to) && type_bits(from) < type_bits(to) ? from : NONE;
}

static int expr_is_nonneg(u32 n) {
	i64 c;
	if (integer_constant(n, &c)) return c >= 0;
	if (n == NONE || node_type[n] == NONE || (NF(n) & F_DUMP) || (node_cfl[n] & C_CAPTURE)) return 0;
	TypeId to = vtype(n);
	if (type_is_int(to) && !type_is_signed(to) && type_bits(to) < 64) return 1;
	TypeId from = widened_from(n, to);
	if (from != NONE && !type_is_signed(from)) return 1;
	/* Dynamic header lengths are signed words and can originate in foreign code. */
	u32 arg = range_builtin_arg(n, BI_LEN);
	return arg != NONE && TK(node_type[arg]) == TY_FIXED;
}

static int key_equal(PlaceKey a, PlaceKey b) {
	return a.kind && a.kind == b.kind && a.decl == b.decl && a.off == b.off;
}

static int place_has_flag(u32 n, int flag) {
	PlaceKey k = place_key_of(n);
	if (!k.kind) return 0;
	if (flag == RF_NONNEG && k.kind == PK_DECL && nonneg_decl(k.decl)) return 1;
	for (u32 i = rfacts.n; i--;)
		if (key_equal(rfacts.v[i].key, k) && (rfacts.v[i].flags & flag)) return 1;
	return 0;
}

static void push_comparison(u32 lhs, int op, u32 rhs) {
	PlaceKey k = place_key_of(lhs);
	if (!k.kind) return;
	i64 c;
	int nonneg = integer_constant(rhs, &c) && c >= 0;
	RangeFact f = {k, 0, {0}, -1};
	if (op == T_LT) {
		f.flags = RF_LT_ANY;
		if (nonneg) f.upper_const = c;
		LenKey len = len_key_of_len_expr(rhs);
		if (len.kind) { f.flags |= RF_LT_LEN; f.len_key = len; }
	} else {
		if (op == T_GT) f.flags |= RF_GT_ANY;
		if ((op == T_GT || op == T_GE) && nonneg) f.flags |= RF_NONNEG;
	}
	if (f.flags) vpush(rfacts, f);
}

/* Only extract comparisons whose evaluated operands cannot mutate the places just read. */
static int range_operand(u32 n) {
	i64 c;
	return integer_constant(n, &c) || place_key_of(n).kind || len_key_of_len_expr(n).kind;
}

static int push_cond_parts(u32 cond) {
	if (!range_plain(cond) || NK(cond) != N_BIN || (node_cfl[cond] & C_OPTCMP)) return 0;
	u32 a = NA(cond), b = NB(cond);
	if (NX(cond) == T_AND) {
		return push_cond_parts(a) && push_cond_parts(b);
	}
	TypeId t = vtype(a);
	if (t == NONE || t != vtype(b) || !type_is_int(t) || !type_is_signed(t) ||
		!range_operand(a) || !range_operand(b)) return 0;
	int op = NX(cond);
	if (op == T_LT || op == T_GT || op == T_LE || op == T_GE) {
		push_comparison(a, op, b);
		push_comparison(b, op == T_LT ? T_GT : op == T_GT ? T_LT : op == T_LE ? T_GE : T_LE, a);
	}
	return 1;
}

static void push_cond_facts(u32 cond) {
	u32 mark = rfacts.n;
	if (!push_cond_parts(cond)) rfacts.n = mark;
}

static void push_range_facts(u32 iter, u32 d, int len_invariant) {
	TypeId t = node_type[iter];
	if (NX(iter) != T_DOTDOT || !type_is_int(t) || !type_is_signed(t) || t != decls.v[d].type ||
		vtype(NA(iter)) != t || vtype(NB(iter)) != t ||
		(decls.v[d].flags & DF_MUT) || !range_unaliased(d)) return;
	RangeFact f = {{PK_DECL, d, 0}, RF_LT_ANY, {0}, -1};
	if (expr_is_nonneg(NA(iter))) f.flags |= RF_NONNEG;
	u32 hi = NB(iter);
	LenKey len = len_key_of_len_expr(hi);
	if (len.kind && (len_invariant || len_stable(len))) { f.flags |= RF_LT_LEN; f.len_key = len; }
	i64 c;
	if (integer_constant(hi, &c) && c >= 0) f.upper_const = c;
	vpush(rfacts, f);
}

static int index_in_bounds(u32 base, u32 idx, TypeId bt) {
	if ((NF(idx) & F_DUMP) || (node_cfl[idx] & C_CAPTURE)) return 0;
	if (TK(bt) == TY_FIXED) {
		i64 c;
		if (integer_constant(idx, &c)) return c >= 0 && (u64)c < types.v[bt].b;
		TypeId it = vtype(idx);
		if (type_is_int(it) && !type_is_signed(it) && type_bits(it) < 32 &&
			((u64)1 << type_bits(it)) <= types.v[bt].b) return 1;
	}
	if (!place_has_flag(idx, RF_NONNEG)) return 0;
	PlaceKey k = place_key_of(idx);
	LenKey len = len_key_of_container(base);
	for (u32 i = rfacts.n; i--;) {
		RangeFact *f = &rfacts.v[i];
		if (!key_equal(k, f->key)) continue;
		if ((f->flags & RF_LT_LEN) && key_equal(f->len_key, len)) return 1;
		if (TK(bt) == TY_FIXED && f->upper_const >= 0 && (u64)f->upper_const <= types.v[bt].b) return 1;
	}
	return 0;
}

static int small_operand(u32 n, TypeId t, int multiply) {
	i64 c;
	if (integer_constant(n, &c))
		return multiply ? c >= INT16_MIN && c <= INT16_MAX : c >= INT32_MIN && c <= INT32_MAX;
	TypeId from = widened_from(n, t);
	return from != NONE && type_bits(from) <= (multiply ? (type_is_signed(from) ? 16 : 31) : 32);
}

static int can_skip_overflow(int op, u32 lhs, u32 rhs, TypeId t) {
	if (gen_unchecked || !type_is_int(t) || !type_is_signed(t) ||
		(op != T_PLUS && op != T_MINUS && op != T_STAR)) return 0;
	i64 c;
	if (vtype(lhs) == t && integer_constant(rhs, &c) && c == 1 && op != T_STAR &&
		place_has_flag(lhs, op == T_PLUS ? RF_LT_ANY : RF_GT_ANY)) return 1;
	return type_bits(t) == 64 && small_operand(lhs, t, op == T_STAR) && small_operand(rhs, t, op == T_STAR);
}
