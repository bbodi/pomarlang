/* A part of gen.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Expressions
 * ====================================================================== */

/* Keep slots until their scope ends. Branch snapshots and outer scope marks
   stay valid when an intervening operation invalidates a proof. */
static void forget_range_facts(void) {
	for (u32 i = 0; i < rfacts.n; i++) rfacts.v[i].key.kind = PK_NONE;
}

static void range_store_barrier(u32 place) {
	while (place != NONE && NK(place) == N_MARK) place = NA(place);
	u32 d = place != NONE && (NK(place) == N_IDENT || NK(place) == N_QUAL) ? node_ref[place] : NONE;
	int indirect = place == NONE || place_key_of(place).kind != PK_DECL;
	for (u32 i = 0; i < rfacts.n; i++) {
		RangeFact *f = &rfacts.v[i];
		if (f->key.kind == PK_NONE) continue;
		if ((d != NONE && f->key.decl == d) || (indirect && f->key.kind == PK_FIELD)) f->key.kind = PK_NONE;
		else if ((f->flags & RF_LT_LEN) && (f->len_key.decl == d || (indirect && !len_stable(f->len_key))))
			f->flags &= ~RF_LT_LEN;
	}
}

static TypeId vtype(u32 n) { return (node_cfl[n] & C_CONV) ? conv_of(n) : node_type[n]; }

static GenValue gen_value(u32 n) {
	GenValue g = gen_expr(n);
	if (node_cfl[n] & C_CONV) {
		TypeId to = conv_of(n);
		if (to != node_type[n]) g = convert(g, node_type[n], to, NT(n));
	}
	return g;
}

/* an Array, [N]T, String or Str (or a pointer to one) given where a Slice is wanted: the address of its header.
   Read-only, the header's first two words already are a Slice, so its address does. A writable slice
   (and a [N]T, which has no header) gets a header of its own, so writes to its len or ptr leave the source alone. */
static tyg_val gen_slice_hdr(u32 a, int own_header) {
	TypeId pt = conv_of(a), at = node_type[a];
	tyg_val h; TypeId src;
	if (node_cfl[a] & C_ADDR) {
		src = at;
		if ((node_cfl[a] & C_TEMP) || !gen_is_place(a)) h = tyg_addr_of(proc, to_mem(gen_expr(a), at));
		else h = tyg_addr_of(proc, gen_place(a));
	} else {
		src = types.v[at].a;
		h = gen_expr(a).val;
	}
	int fixed = TK(src) == TY_FIXED;
	if (!own_header && !fixed) return h;
	tyg_addr t = temp(types.v[pt].a);
	if (fixed) {
		tyg_store(proc, t, h);
		tyg_store(proc, addr_off(t, 8), int_const(types.v[src].b));
	} else {
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		tyg_store(proc, t, tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)), 0)));
		tyg_store(proc, addr_off(t, 8), tyg_load(proc, TYG_I64, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)), 8)));
	}
	return tyg_addr_of(proc, t);
}
static tyg_val gen_slice_arg(u32 a) { return gen_slice_hdr(a, types.v[conv_of(a)].b != 0); }

/* a pointer argument: an implicit address, or a pointer value */
static tyg_val gen_ptr_arg(u32 a) {
	if ((node_cfl[a] & C_CONV) && TK(conv_of(a)) == TY_PTR && TK(types.v[conv_of(a)].a) == TY_SLICE) return gen_slice_arg(a);
	if (node_cfl[a] & C_ADDR) {
		if ((node_cfl[a] & C_TEMP) || !gen_is_place(a)) {
			GenValue g = gen_expr(a);
			return tyg_addr_of(proc, to_mem(g, node_type[a]));
		}
		return tyg_addr_of(proc, gen_place(a));
	}
	return gen_value(a).val;
}

/* Bypass address escape tracking only for a direct, noncapturing borrow.
   Conversions, computed pointers and derived views use the normal path. */
static tyg_val gen_call_ptr_arg(u32 a, SigParam *sp) {
	if (param_deref_only && sp->decl < decls.n && param_deref_only[sp->decl] &&
			!(node_cfl[a] & (C_CONV | C_TEMP | C_CAPTURE)) && !(NF(a) & F_DUMP)) {
		u32 place = NK(a) == N_ADDR ? NA(a) : (node_cfl[a] & C_ADDR) ? a : NONE;
		if (place != NONE && gen_is_place(place)) {
			tyg_addr slot = gen_place(place);
			if (slot.kind == TYG_ADDR_LOCAL && (u32)slot.base < local_aliasing.n &&
					types.v[sp->type].b && local_aliasing.v[slot.base] == TYG_LOCAL_IMMUTABLE)
				local_aliasing.v[slot.base] = 0;
			return (tyg_addr_of)(proc, slot);
		}
	}
	return gen_ptr_arg(a);
}

/* an argument for a parameter of type pt. A Slice parameter's is checked like a pointer to one (an Array, a [N]T,
   a Str, &mut x): the header that pointer reaches is the value. */
/* is the argument a for the parameter type pt generated as a pointer: a *T, or &x and mut p given for a ?*T,
   which is that pointer (the checker's opt_ptr_arg) */
static int ptr_param(u32 a, TypeId pt) {
	if (TK(pt) == TY_PTR) return 1;
	return type_opt_niche(pt) && TK(types.v[pt].a) == TY_PTR && (NK(a) == N_ADDR || (NK(a) == N_MARK && NX(a) == MARK_MUT));
}
static GenValue gen_arg(u32 a, TypeId pt) {
	if (TK(pt) != TY_SLICE) return gen_value(a);
	TypeId c = conv_of(a), t = node_type[a];
	if ((node_cfl[a] & C_ADDR) || (c != NONE && TK(c) == TY_PTR) || (t != NONE && TK(t) == TY_PTR))
		return gv_mem(tyg_at_val(gen_ptr_arg(a), 0));
	return gen_value(a);
}

static GenValue gen_block_value(u32 b);
static GenValue gen_call(u32 n);
static tyg_val hdr_field(tyg_val h, int off) { return tyg_load(proc, TYG_I64, hdr_word(tyg_at_val(h, 0), off)); }
static tyg_val hdr_ptr(tyg_val h, int off) { return tyg_load(proc, TYG_PTR, hdr_word(tyg_at_val(h, 0), off)); }
/* a pointer word of a Map handle or of the runtime's map record: untyped, as a handle can sit in any field */
static tyg_val map_word(tyg_val h, int off) { return tyg_load(proc, TYG_PTR, tyg_at_val(h, off)); }
static GenValue gen_if(u32 n, int as_value);
static GenValue gen_ifas(u32 n, int as_value);
static tyg_addr scrut_addr(u32 scrut, TypeId *u);
static GenValue gen_iflet(u32 n, int as_value);
static GenValue gen_match(u32 n, int as_value);
static GenValue gen_orelse(u32 n);

/* ---- operators ---- */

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
	tyg_scalar s = scalar_of(t);
	int sg = type_is_signed(t);
	tyg_block bad = tyg_block_new(proc), ok = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, b, tyg_iconst(proc, s, 0)), bad, ok);
	tyg_block_set(proc, bad);
	panic_at(arith_tok, op == T_SLASH ? "division by zero" : "remainder by zero");
	tyg_block_set(proc, ok);
	if (!sg) return tyg_bin(proc, op == T_SLASH ? TYG_UDIV : TYG_UREM, a, b);
	tyg_local r = tyg_local_new(proc, 8, 8);
	tyg_block neg1 = tyg_block_new(proc), plain = tyg_block_new(proc), done = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, b, tyg_iconst(proc, s, -1)), neg1, plain);
	tyg_block_set(proc, neg1);
	tyg_store(proc, tyg_at_local(r, 0), op == T_SLASH ? tyg_un(proc, TYG_NEG, a) : tyg_iconst(proc, s, 0));
	tyg_jump(proc, done);
	tyg_block_set(proc, plain);
	tyg_store(proc, tyg_at_local(r, 0), tyg_bin(proc, op == T_SLASH ? TYG_SDIV : TYG_SREM, a, b));
	tyg_jump(proc, done);
	tyg_block_set(proc, done);
	return tyg_load(proc, s, tyg_at_local(r, 0));
}

/* + - * on integers panic on overflow, also in --release; --unchecked and the
   wrapping_ builtins wrap. Each check runs at the operand width. */
static __thread int wrapping_now;

static tyg_val checked(int op, tyg_val a, tyg_val b, TypeId t) {
	int sg = type_is_signed(t);
	tyg_ovfop o = op == T_PLUS ? (sg ? TYG_SADD_OVF : TYG_UADD_OVF) : op == T_MINUS ? (sg ? TYG_SSUB_OVF : TYG_USUB_OVF) : (sg ? TYG_SMUL_OVF : TYG_UMUL_OVF);
	tyg_val bad, r = tyg_bin_ovf(proc, o, a, b, &bad);
	tyg_block over = tyg_block_new(proc), fine = tyg_block_new(proc);
	tyg_branch(proc, bad, over, fine);
	tyg_block_set(proc, over);
	panic_at(arith_tok, "integer overflow");
	tyg_block_set(proc, fine);
	return r;
}

static tyg_val arith(int op, tyg_val a, tyg_val b, TypeId t) {
	int f = type_is_float(t), s = type_is_signed(t);
	if (!f && (op == T_SLASH || op == T_PERCENT)) return int_divide(op, a, b, t);
	if (!f && !gen_unchecked && !wrapping_now && arith_tok != NONE && (op == T_PLUS || op == T_MINUS || op == T_STAR)) return checked(op, a, b, t);
	switch (op) {
	case T_PLUS: return tyg_bin(proc, f ? TYG_FADD : TYG_ADD, a, b);
	case T_MINUS: return tyg_bin(proc, f ? TYG_FSUB : TYG_SUB, a, b);
	case T_STAR: return tyg_bin(proc, f ? TYG_FMUL : TYG_MUL, a, b);
	case T_SLASH: return tyg_bin(proc, f ? TYG_FDIV : s ? TYG_SDIV : TYG_UDIV, a, b);
	case T_PERCENT: return tyg_bin(proc, s ? TYG_SREM : TYG_UREM, a, b);
	case T_AMP: return tyg_bin(proc, TYG_AND, a, b);
	case T_PIPE: return tyg_bin(proc, TYG_OR, a, b);
	case T_CARET: return tyg_bin(proc, TYG_XOR, a, b);
	case T_SHL: return tyg_bin(proc, TYG_SHL, a, b);
	case T_SHR: return tyg_bin(proc, s ? TYG_ASHR : TYG_LSHR, a, b);
	}
	return a;
}

/* a compared with b, both of type t: Str by its bytes, an enum without payloads (== and != only) by its tag */
static tyg_val cmp_values(int op, GenValue a, GenValue b, TypeId t) {
	if (TK(t) == TY_STR) {
		tyg_val c = rtcall("rt_str_cmp", 'l', "pp", tyg_addr_of(proc, a.addr), tyg_addr_of(proc, b.addr));
		return tyg_cmp(proc, cmp_cond(op, TYPE_INT), c, int_const(0));
	}
	if (!is_scalar(t)) {   /* an enum without payloads: its tag */
		tyg_val ta = tag_load(a.addr, t), tb = tag_load(b.addr, t);
		return tyg_cmp(proc, op == T_EQEQ ? TYG_EQ : TYG_NE, ta, tb);
	}
	return tyg_cmp(proc, cmp_cond(op, t), a.val, b.val);
}

static int is_some_call(u32 n) { return NK(n) == N_CALL && (node_cfl[n] & C_BUILTIN) && node_ref[n] == BI_SOME; }
static void push_arg(tyg_arg *args, int *na, GenValue g, TypeId t);
/* the payload of an optional at o, of type t, against the value v: by the op::eq the checker found, or as == compares */
static tyg_val opt_payload_cmp(u32 n, int op, tyg_addr o, TypeId ot, GenValue v) {
	TypeId inner = types.v[ot].a;
	GenValue held = load(addr_off(o, types.v[ot].payload_off), inner);
	u32 eq = NONE;
	for (u32 i = 0; i + 1 < opt_eqs.n; i += 2) if (opt_eqs.v[i] == n) { eq = opt_eqs.v[i + 1]; break; }
	if (eq == NONE) return cmp_values(op, held, v, inner);
	tyg_arg args[2]; int na = 0;
	push_arg(args, &na, hold(held, inner), inner);
	push_arg(args, &na, hold(v, inner), inner);
	if (gen_shadow) trace_line(NT(n));
	tyg_val same = tyg_call(proc, sig_of(decls.v[eq].aux), tyg_direct(decl_sym(eq)), args, na, NULL, NULL);
	return op == T_EQEQ ? same : tyg_cmp(proc, TYG_EQ, same, tyg_iconst(proc, TYG_I8, 0));
}
/* o == p of two ?T: equal when both are none, or both hold equal values; != is the opposite */
static GenValue gen_opt_cmp_both(u32 n) {
	int op = NX(n);
	TypeId ot = node_type[NA(n)];
	GenValue left = gen_value(NA(n)), right = gen_value(NB(n));
	if (type_opt_niche(ot)) {   /* none is the null pointer: one word each */
		tyg_val word_left = left.mem ? tyg_load(proc, TYG_PTR, left.addr) : left.val;
		tyg_val word_right = right.mem ? tyg_load(proc, TYG_PTR, right.addr) : right.val;
		return gv_val(tyg_cmp(proc, op == T_EQEQ ? TYG_EQ : TYG_NE, word_left, word_right));
	}
	left = gv_mem(to_mem(left, ot)); right = gv_mem(to_mem(right, ot));
	tyg_addr r = temp(TYPE_BOOL);
	tyg_val tag_left = tag_load(left.addr, ot), tag_right = tag_load(right.addr, ot);
	/* tags that differ: not equal; the same: equal, unless both are some and the values differ */
	tyg_store(proc, r, tyg_cmp(proc, op == T_EQEQ ? TYG_EQ : TYG_NE, tag_left, tag_right));
	tyg_val both_some = tyg_cmp(proc, TYG_EQ, tyg_bin(proc, TYG_AND, tag_left, tag_right), tyg_iconst(proc, TYG_I32, 1));   /* tag 1 is some */
	tyg_block more = tyg_block_new(proc), done = tyg_block_new(proc);
	tyg_branch(proc, both_some, more, done);
	tyg_block_set(proc, more);
	TypeId inner = types.v[ot].a;
	tyg_store(proc, r, opt_payload_cmp(n, op, left.addr, ot, load(addr_off(right.addr, types.v[ot].payload_off), inner)));
	tyg_jump(proc, done);
	tyg_block_set(proc, done);
	return gv_val(tyg_load(proc, TYG_I8, r));
}
/* o == v, o == some(v) (C_OPTCMP): o holds a value, and it equals v; != is the opposite */
static GenValue gen_opt_cmp(u32 n) {
	int op = NX(n), left = TK(node_type[NA(n)]) == TY_OPT && !(TK(node_type[NB(n)]) == TY_OPT && is_some_call(NA(n)) && !is_some_call(NB(n)));
	u32 opt_n = left ? NA(n) : NB(n), val_n = left ? NB(n) : NA(n);
	if (TK(node_type[val_n]) == TY_OPT && !is_some_call(val_n)) return gen_opt_cmp_both(n);
	if (TK(node_type[val_n]) == TY_OPT) val_n = extra.v[NB(val_n) + 1];   /* the v of some(v) */
	GenValue o, v;
	if (left) { o = gen_value(opt_n); v = gen_value(val_n); } else { v = gen_value(val_n); o = gen_value(opt_n); }
	TypeId ot = node_type[opt_n];
	o = gv_mem(to_mem(o, ot));   /* a ?*T comes in a register */
	tyg_addr r = temp(TYPE_BOOL);
	tyg_store(proc, r, tyg_iconst(proc, TYG_I8, op == T_NE));
	tyg_block more = tyg_block_new(proc), done = tyg_block_new(proc);
	tyg_val has = tyg_cmp(proc, TYG_EQ, tag_load(o.addr, ot), tyg_iconst(proc, TYG_I32, 1));   /* tag 1 is some */
	tyg_branch(proc, has, more, done);
	tyg_block_set(proc, more);
	tyg_store(proc, r, opt_payload_cmp(n, op, o.addr, ot, v));
	tyg_jump(proc, done);
	tyg_block_set(proc, done);
	return gv_val(tyg_load(proc, TYG_I8, r));
}

static GenValue gen_bin(u32 n) {
	int op = NX(n);
	if (node_cfl[n] & C_OPTCMP) return gen_opt_cmp(n);
	if (op == T_AND || op == T_OR) {
		tyg_addr r = temp(TYPE_BOOL);
		tyg_val a = gen_value(NA(n)).val;
		tyg_store(proc, r, a);
		tyg_block more = tyg_block_new(proc), done = tyg_block_new(proc);
		if (op == T_AND) tyg_branch(proc, a, more, done); else tyg_branch(proc, a, done, more);
		tyg_block_set(proc, more);
		tyg_val b = gen_value(NB(n)).val;
		tyg_store(proc, r, b);
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_val(tyg_load(proc, TYG_I8, r));
	}
	GenValue a = gen_value(NA(n));
	GenValue b = gen_value(NB(n));
	arith_tok = NT(n);
	if (op == T_SHL || op == T_SHR) return gv_val(arith(op, a.val, num_convert(b.val, vtype(NB(n)), node_type[n]), node_type[n]));
	if (op == T_EQEQ || op == T_NE || op == T_LT || op == T_LE || op == T_GT || op == T_GE) {
		/* optionals compared with none, and payload-less enums, compare their tags */
		return gv_val(cmp_values(op, a, b, vtype(NA(n))));
	}
	if (!wrapping_now && can_skip_overflow(op, NA(n), NB(n), node_type[n])) arith_tok = NONE;
	return gv_val(arith(op, a.val, b.val, node_type[n]));
}

/* ---- constructors and literals ---- */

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
		GenValue v = gen_value(args[i]);
		if (tsize(f.type)) store(addr_off(a, f.offset), v, f.type);
	}
	if (args != small) free(args);
}

static GenValue gen_construct(u32 n) {
	TypeId t = node_type[n];
	tyg_addr a = temp(t);
	if (tsize(t)) tyg_zero(proc, a, tsize(t));
	gen_field_inits(t, a, node_aux[n]);
	return gv_mem(a);
}

static GenValue gen_strlit(StrId s) {
	tyg_addr a = temp(TYPE_STR);
	tyg_store(proc, a, str_ptr(s));
	tyg_store(proc, addr_off(a, 8), int_const(text_len(s)));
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
		tyg_scalar fs = scalar_of(from);
		tyg_val x = v;
		tyg_val c1 = tyg_cmp(proc, TYG_FGE, x, tyg_fconst(proc, fs, lo));
		tyg_val c2 = tyg_cmp(proc, TYG_FLT, x, tyg_fconst(proc, fs, hi));
		check_or_panic(tyg_bin(proc, TYG_AND, c1, c2), tok, msg);
		return;
	}
	/* integers: widen to 64 bits with the source's sign, compare against the target's range */
	tyg_val x = num_convert(v, from, type_is_signed(from) ? TYPE_INT : TYPE_U64);
	int fs = type_is_signed(from);
	tyg_val ok;
	if (ts) {
		i64 lo = tb == 64 ? INT64_MIN : -(1ll << (tb - 1)), hi = tb == 64 ? INT64_MAX : (1ll << (tb - 1)) - 1;
		if (fs) ok = tyg_bin(proc, TYG_AND, tyg_cmp(proc, TYG_SGE, x, int_const(lo)), tyg_cmp(proc, TYG_SLE, x, int_const(hi)));
		else ok = tyg_cmp(proc, TYG_ULE, x, int_const(hi));
	} else {
		u64 hi = tb == 64 ? UINT64_MAX : (1ull << tb) - 1;
		if (fs) ok = tyg_bin(proc, TYG_AND, tyg_cmp(proc, TYG_SGE, x, int_const(0)), tyg_cmp(proc, TYG_ULE, x, int_const((i64)hi)));
		else ok = tyg_cmp(proc, TYG_ULE, x, int_const((i64)hi));
	}
	check_or_panic(ok, tok, msg);
}

typedef struct { u32 offset; tyg_sym target; } ConstReloc;
typedef VEC(ConstReloc) ConstRelocs;
static __thread u32 literal_serial;
/* [N][M]T(fill = x) fills node_aux levels down: the type x is and how many of it make the whole, nested
   [N]T being contiguous */
static TypeId fill_unit(u32 n, u32 *count) {
	TypeId u = types.v[node_type[n]].a; u32 c = types.v[node_type[n]].b;
	for (u32 d = 0; d < node_aux[n]; d++) { c *= types.v[u].b; u = types.v[u].a; }
	*count = c; return u;
}
/* a constant being built: its bytes, and the addresses the linker fills in */
typedef struct { u8 *bytes; u32 size; TypeId type; ConstRelocs relocs; } ConstVal;
/* the parameters and lets of a function run at compile time */
typedef struct { struct { u32 decl; ConstVal val; } vars[32]; int n; } ConstEvalEnv;
static tyg_sym array_literal_data(u32 n, ConstEvalEnv *env, int depth, int writable);
/* One number constant converted as the cast converts it at run time. 0: no value to write, as the checked
   cast panics there (NaN or a float past the integer's range, a finite f64 past f32's). */
static int constant_convert(const u8 *raw, TypeId from, TypeId to, int checked, u8 *out) {
	double d;
	if (TK(from) == TY_F32) { float q; memcpy(&q, raw, 4); d = q; }
	else if (TK(from) == TY_F64) memcpy(&d, raw, 8);
	else {
		u64 v = 0; memcpy(&v, raw, tsize(from));
		int spare = 64 - type_bits(from);
		d = type_is_signed(from) ? (double)((i64)(v << spare) >> spare) : (double)v;
	}
	if (TK(to) == TY_F64) { memcpy(out, &d, 8); return 1; }
	if (TK(to) == TY_F32) {
		double ad = d < 0 ? -d : d;
		if (ad > 3.4028234663852886e38 && ad < (double)INFINITY) {   /* finite, past f32: #cast rounds it to infinity */
			if (checked) return 0;
			d = d < 0 ? -(double)INFINITY : (double)INFINITY;
		}
		float q = (float)d; memcpy(out, &q, 4); return 1;
	}
	int tb = type_bits(to), ts = type_is_signed(to);
	double lo = ts ? -ldexp(1.0, tb - 1) : 0.0, hi = ts ? ldexp(1.0, tb - 1) : ldexp(1.0, tb);
	u64 v;
	if (d >= lo && d < hi) v = ts ? (u64)(i64)d : (u64)d;
	else if (!checked && d >= -ldexp(1.0, 63) && d < ldexp(1.0, 63)) v = (u64)(i64)d;   /* #cast keeps the low bits */
	else return 0;
	memcpy(out, &v, tsize(to)); return 1;
}
/* ---- a global's initializer as bytes ----
   No code runs before main, so every global is data in the object. constant_bytes_env lays out what the
   checker's static_is_const accepted, form for form: change the two together. A panic the code would have
   raised at run time (an overflow, an index past the end) is a compile error here. */

static int constant_bytes_env(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth);
static int const_node_bytes(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth);

static COLD void const_fail(u32 n, const char *msg) {
	fprintf(stderr, "%s:%lld: error: %s in a global's initializer\n", shown_path(toks.v[NT(n)].mod), (long long)line_of(NT(n)), msg);
	exit(1);
}
static ConstVal cv_new(TypeId t) { ConstVal v; memset(&v, 0, sizeof v); v.size = tsize(t); v.type = t; v.bytes = xcalloc(v.size + 8); return v; }
static void cv_free(ConstVal *v) { free(v->bytes); free(v->relocs.v); v->bytes = NULL; v->relocs.v = NULL; v->relocs.n = 0; }
/* the relocations of src in [lo, hi), moved to start at to */
static void cr_copy(ConstRelocs *dst, const ConstRelocs *src, u32 lo, u32 hi, u32 to) {
	for (u32 i = 0; i < src->n; i++) {
		ConstReloc r = src->v[i];
		if (r.offset < lo || r.offset >= hi) continue;
		r.offset = r.offset - lo + to; vpush(*dst, r);
	}
}
/* an integer or bool of type t at p, widened to 64 bits with its sign */
static u64 cv_int(const u8 *p, TypeId t) {
	u64 v = 0; memcpy(&v, p, tsize(t));
	if (TK(t) == TY_BOOL || !type_is_int(t)) return v;
	int spare = 64 - type_bits(t);
	return type_is_signed(t) ? (u64)((i64)(v << spare) >> spare) : v;
}
static double cv_float(const u8 *p, TypeId t) {
	if (TK(t) == TY_F32) { float q; memcpy(&q, p, 4); return q; }
	double d; memcpy(&d, p, 8); return d;
}
static void cv_put_float(u8 *p, TypeId t, double d) {
	if (TK(t) == TY_F32) { float q = (float)d; memcpy(p, &q, 4); } else memcpy(p, &d, 8);
}
/* little endian: the low bytes are the value */
static void cv_put_int(u8 *p, TypeId t, u64 v) { memcpy(p, &v, tsize(t)); }
static void cv_tag(u8 *p, TypeId t, u32 tag) { if (!type_opt_niche(t)) memcpy(p, &tag, type_tag_size(t)); }
static u32 cv_tag_at(const u8 *p, TypeId t) { u32 tag = 0; memcpy(&tag, p, type_tag_size(t)); return tag; }
/* n as a value of type t, in a buffer of its own */
static int cv_eval(u32 n, TypeId t, ConstVal *out, ConstEvalEnv *env, int depth) {
	*out = cv_new(t);
	if (constant_bytes_env(n, t, out->bytes, 0, &out->relocs, env, depth)) return 1;
	cv_free(out); return 0;
}
/* n laid out as its own type, before any conversion */
static int cv_eval_node(u32 n, ConstVal *out, ConstEvalEnv *env, int depth) {
	*out = cv_new(node_type[n]);
	if (const_node_bytes(n, node_type[n], out->bytes, 0, &out->relocs, env, depth)) return 1;
	cv_free(out); return 0;
}
/* constant bytes as read-only data of their own, for a view to point at */
static tyg_sym const_data_sym(const u8 *bytes, u32 size, const ConstRelocs *relocs, u32 align) {
	char name[64]; snprintf(name, sizeof name, ".Lconst_%u", literal_serial++);
	tyg_sym sym = tyg_symbol(out_module, name, 0);
	u8 zero = 0;
	tyg_data(out_module, sym, TYG_SECTION_RODATA, size ? bytes : &zero, size ? size : 1, align);
	for (u32 i = 0; i < relocs->n; i++) tyg_data_reloc(out_module, sym, relocs->v[i].offset, 8, relocs->v[i].target, 0);
	return sym;
}

static int convert_const_bytes(const u8 *src, const ConstRelocs *srel, TypeId from, TypeId to, u8 *dst, u32 off, ConstRelocs *drel);
/* the part of src at lo, of type from, converted */
static int convert_const_part(const u8 *src, const ConstRelocs *srel, u32 lo, TypeId from, TypeId to, u8 *dst, u32 off, ConstRelocs *drel) {
	ConstRelocs part = {0};
	cr_copy(&part, srel, lo, lo + tsize(from), 0);
	int ok = convert_const_bytes(src + lo, &part, from, to, dst, off, drel);
	free(part.v); return ok;
}
/* convert() on constant bytes: the conversions the checker's const_conv_ok allows, in the same order */
static int convert_const_bytes(const u8 *src, const ConstRelocs *srel, TypeId from, TypeId to, u8 *dst, u32 off, ConstRelocs *drel) {
	Type *f = &types.v[from], *t = &types.v[to];
	if (from == to) { memcpy(dst + off, src, tsize(to)); cr_copy(drel, srel, 0, tsize(to), off); return 1; }
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) {
		if (f->kind != TY_BOOL && (type_is_float(from) || type_is_float(to))) return constant_convert(src, from, to, 0, dst + off);
		u64 v = cv_int(src, from);
		if (type_is_float(to)) cv_put_float(dst + off, to, (double)v); else cv_put_int(dst + off, to, v);
		return 1;
	}
	if ((f->kind == TY_PTR && t->kind == TY_PTR) || (f->kind == TY_FNPTR && t->kind == TY_FNPTR)) {
		memcpy(dst + off, src, 8); cr_copy(drel, srel, 0, 8, off); return 1;
	}
	if (((f->flags & TF_VARIANT) && f->a == to) || (t->kind == TY_ERRSET && (f->flags & TF_ERROR))) {
		cv_tag(dst + off, to, (f->flags & TF_VARIANT) ? f->b : f->tag);
		memcpy(dst + off + t->payload_off, src, tsize(from)); cr_copy(drel, srel, 0, tsize(from), off + t->payload_off);
		return 1;
	}
	if (t->kind == TY_ERRSET && f->kind == TY_ERRSET) {
		memcpy(dst + off, src, 4);
		u32 ps = f->size - f->payload_off;
		memcpy(dst + off + t->payload_off, src + f->payload_off, ps); cr_copy(drel, srel, f->payload_off, f->size, off + t->payload_off);
		return 1;
	}
	if (t->kind == TY_OPT && f->kind == TY_OPT && type_is_error(f->a)) {   /* ?Small as ?Big: none stays none */
		if (!cv_tag_at(src, from)) return 1;
		cv_tag(dst + off, to, 1);
		return convert_const_part(src, srel, f->payload_off, f->a, t->a, dst, off + t->payload_off, drel);
	}
	if (t->kind == TY_OPT && f->kind == TY_OPT) { memcpy(dst + off, src, tsize(to)); cr_copy(drel, srel, 0, tsize(to), off); return 1; }
	if (t->kind == TY_OPT) {
		if (f->kind == TY_NONE_LIT) return 1;
		if (type_opt_niche(to)) return convert_const_bytes(src, srel, from, t->a, dst, off, drel);
		cv_tag(dst + off, to, 1);
		return convert_const_bytes(src, srel, from, t->a, dst, off + t->payload_off, drel);
	}
	if (t->kind == TY_RESULT && f->kind == TY_RESULT) {
		u32 tag = cv_tag_at(src, from);
		cv_tag(dst + off, to, tag);
		if (tag) return convert_const_part(src, srel, f->payload_off, f->b, t->b, dst, off + t->payload_off, drel);
		if (tsize(t->a)) {
			memcpy(dst + off + t->payload_off, src + f->payload_off, tsize(t->a));
			cr_copy(drel, srel, f->payload_off, f->payload_off + tsize(t->a), off + t->payload_off);
		}
		return 1;
	}
	if (t->kind == TY_RESULT) {
		int is_err = type_is_error(from);
		cv_tag(dst + off, to, (u32)is_err);
		return convert_const_bytes(src, srel, from, is_err ? t->b : t->a, dst, off + t->payload_off, drel);
	}
	if ((f->kind == TY_STRING && t->kind == TY_STR) || ((f->kind == TY_ARRAY || f->kind == TY_SLICE) && t->kind == TY_SLICE)) {
		memcpy(dst + off, src, 16); cr_copy(drel, srel, 0, 16, off); return 1;
	}
	if (f->kind == TY_FIXED && t->kind == TY_SLICE) {   /* the view points at a copy of the [N]T, which nothing can change */
		ConstReloc r = {off, const_data_sym(src, tsize(from), srel, talign(f->a))}; vpush(*drel, r);
		u64 len = f->b; memcpy(dst + off + 8, &len, 8);
		return 1;
	}
	return 0;
}
/* a conversion that changes the bytes: two pointer types, or two names of one layout, are laid out as they are */
static int const_conv_real(TypeId from, TypeId to) {
	if (from == to || from == NONE || to == NONE) return 0;
	int fk = TK(from), tk = TK(to);
	if ((fk == TY_PTR && tk == TY_PTR) || (fk == TY_FNPTR && tk == TY_FNPTR)) return 0;
	return const_conv_ok(from, to);
}

/* a number, char or bool literal, a folded constant or -literal, straight into t */
static int const_number(u32 n, TypeId t, u8 *out) {
	int k = TK(t);
	int neg = NK(n) == N_UN && NX(n) == T_MINUS && !(node_cfl[n] & C_FOLD);
	u32 lit = neg ? NA(n) : n; u64 v;
	int float_bits = 0, is_signed = 0;   /* v holds a double's bits; else an integer, with a sign when folded as one */
	if (node_cfl[n] & C_FOLD) { v = nums.v[node_aux[n]]; float_bits = type_is_float(node_type[n]); is_signed = !float_bits && type_is_signed(node_type[n]); }
	else if (NK(lit) == N_INT || NK(lit) == N_CHAR) v = nums.v[NA(lit)];   /* an integer, whatever type the 3 of [3]f32[0.5, 3] has */
	else if (NK(lit) == N_FLOAT) { v = nums.v[NA(lit)]; float_bits = 1; }
	else if (NK(lit) == N_BOOL) v = NX(lit);
	else return 0;
	if (type_is_float(t)) {
		double f;
		if (float_bits) memcpy(&f, &v, 8); else f = is_signed ? (double)(i64)v : (double)v;
		if (neg) f = -f;
		if (k == TY_F32) { float q = (float)f; memcpy(out, &q, 4); }
		else memcpy(out, &f, 8);
	} else { if (neg) v = 0ull - v; memcpy(out, &v, tsize(t)); }
	return 1;
}
/* n as a number or bool of type t: an integer widened with its sign in *iv, a float in *fv */
static int cv_scalar(u32 n, TypeId t, u64 *iv, double *fv, ConstEvalEnv *env, int depth) {
	u8 raw[16] = {0}; ConstRelocs none = {0};
	int ok = constant_bytes_env(n, t, raw, 0, &none, env, depth) && none.n == 0;
	free(none.v);
	if (!ok) return 0;
	if (type_is_float(t)) *fv = cv_float(raw, t); else *iv = cv_int(raw, t);
	return 1;
}
/* v as an integer of type t: 0 when it is out of t's range */
static int cv_fits(u64 v, int from_signed, TypeId t) {
	int tb = type_bits(t), ts = type_is_signed(t);
	if (from_signed && (i64)v < 0) return ts && (tb == 64 || (i64)v >= -(1ll << (tb - 1)));
	if (ts) return tb == 64 ? v <= (u64)INT64_MAX : v <= (1ull << (tb - 1)) - 1;
	return tb == 64 || v <= (1ull << tb) - 1;
}
/* + - * on two integers of type t, with the overflow check the generated code makes */
static u64 const_arith(u32 n, int op, u64 a, u64 b, TypeId t) {
	int sg = type_is_signed(t), bits = type_bits(t), over = 0;
	u64 r = op == T_PLUS ? a + b : op == T_MINUS ? a - b : a * b;
	if (bits < 64) over = !cv_fits(r, sg, t) || (!sg && op == T_MINUS && a < b);
	else if (sg) {
		i64 x = (i64)a, y = (i64)b;
		if (op == T_PLUS) over = (i64)((a ^ r) & (b ^ r)) < 0;
		else if (op == T_MINUS) over = (i64)((a ^ b) & (a ^ r)) < 0;
		else over = x && y && ((x == -1 && y == INT64_MIN) || (y == -1 && x == INT64_MIN) || (i64)r / y != x);
	} else over = op == T_PLUS ? r < a : op == T_MINUS ? a < b : (a && r / a != b);
	if (over && !gen_unchecked) const_fail(n, "integer overflow");
	return r;
}
static int const_unary(u32 n, TypeId t, u8 *out, ConstEvalEnv *env, int depth) {
	u64 v = 0; double f = 0;
	if (!cv_scalar(NA(n), t, &v, &f, env, depth)) return 0;
	if (type_is_float(t)) { if (NX(n) != T_MINUS) return 0; cv_put_float(out, t, -f); return 1; }
	if (NX(n) == T_MINUS) {
		i64 min = type_bits(t) == 64 ? INT64_MIN : -(1ll << (type_bits(t) - 1));
		if (type_is_signed(t) && (i64)v == min && !gen_unchecked) const_fail(n, "integer overflow");
		v = 0ull - v;
	} else if (NX(n) == T_NOT) v = !v;
	else v = ~v;
	cv_put_int(out, t, v); return 1;
}
static int const_binary(u32 n, TypeId t, u8 *out, ConstEvalEnv *env, int depth) {
	int op = NX(n);
	u64 a = 0, b = 0; double fa = 0, fb = 0;
	if (op == T_AND || op == T_OR) {   /* the right side runs only when the left does not decide */
		if (!cv_scalar(NA(n), TYPE_BOOL, &a, &fa, env, depth)) return 0;
		if ((op == T_AND) == (a != 0) && !cv_scalar(NB(n), TYPE_BOOL, &a, &fa, env, depth)) return 0;
		out[0] = a != 0; return 1;
	}
	if (op == T_EQEQ || op == T_NE || op == T_LT || op == T_LE || op == T_GT || op == T_GE) {
		TypeId ot = vtype(NA(n));
		if (!cv_scalar(NA(n), ot, &a, &fa, env, depth) || !cv_scalar(NB(n), ot, &b, &fb, env, depth)) return 0;
		int lt, eq;
		if (type_is_float(ot)) { lt = fa < fb; eq = fa == fb; }
		else if (type_is_int(ot) && type_is_signed(ot)) { lt = (i64)a < (i64)b; eq = a == b; }
		else { lt = a < b; eq = a == b; }
		int un = type_is_float(ot) && (fa != fa || fb != fb);   /* NaN: every comparison but != is false */
		out[0] = op == T_EQEQ ? eq : op == T_NE ? !eq : un ? 0 : op == T_LT ? lt : op == T_LE ? lt || eq : op == T_GT ? !lt && !eq : !lt;
		return 1;
	}
	if (op == T_SHL || op == T_SHR) {
		TypeId ct = vtype(NB(n));
		if (!type_is_int(t) || !cv_scalar(NA(n), t, &a, &fa, env, depth) || !cv_scalar(NB(n), ct, &b, &fb, env, depth)) return 0;
		if (b >= (u64)type_bits(t)) const_fail(n, "shift count out of range");
		u64 r = op == T_SHL ? a << b : type_is_signed(t) ? (u64)((i64)a >> b) : a >> b;
		cv_put_int(out, t, r); return 1;
	}
	if (!cv_scalar(NA(n), t, &a, &fa, env, depth) || !cv_scalar(NB(n), t, &b, &fb, env, depth)) return 0;
	if (type_is_float(t)) {
		double r;
		if (TK(t) == TY_F32) {   /* at f32 precision, as the code computes it */
			float x = (float)fa, y = (float)fb;
			if (op == T_PLUS) r = x + y; else if (op == T_MINUS) r = x - y; else if (op == T_STAR) r = x * y; else if (op == T_SLASH) r = x / y; else return 0;
		} else if (op == T_PLUS) r = fa + fb; else if (op == T_MINUS) r = fa - fb; else if (op == T_STAR) r = fa * fb; else if (op == T_SLASH) r = fa / fb; else return 0;
		cv_put_float(out, t, r); return 1;
	}
	if (!type_is_int(t)) {   /* bool & | ^ */
		if (op != T_AMP && op != T_PIPE && op != T_CARET) return 0;
		out[0] = (u8)(op == T_AMP ? a & b : op == T_PIPE ? a | b : a ^ b); return 1;
	}
	u64 r;
	switch (op) {
	case T_PLUS: case T_MINUS: case T_STAR: r = const_arith(n, op, a, b, t); break;
	case T_SLASH: case T_PERCENT:
		if (!b) const_fail(n, op == T_SLASH ? "division by zero" : "remainder by zero");
		if (!type_is_signed(t)) r = op == T_SLASH ? a / b : a % b;
		else if ((i64)b == -1) r = op == T_SLASH ? 0ull - a : 0;   /* MIN / -1 wraps, as at run time */
		else r = op == T_SLASH ? (u64)((i64)a / (i64)b) : (u64)((i64)a % (i64)b);
		break;
	case T_AMP: r = a & b; break;
	case T_PIPE: r = a | b; break;
	case T_CARET: r = a ^ b; break;
	default: return 0;
	}
	cv_put_int(out, t, r); return 1;
}
static int const_cast(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	TypeId it = vtype(NB(n));
	int ik = TK(it), k = TK(t), ip = ik == TY_PTR || ik == TY_FNPTR, tp = k == TY_PTR || k == TY_FNPTR;
	if (NX(n) == CAST_TAG) return 0;
	if (NX(n) == CAST_BITS) {
		/* #bitcast keeps the bits. A numeric convert would turn math::NAN into a huge finite float. */
		if (!tsize(it) || tsize(it) != tsize(t)) return 0;
		return constant_bytes_env(NB(n), it, bytes, off, relocs, env, depth);
	}
	if (NX(n) == CAST_VARIANT) {   /* Color(n) */
		u64 v = 0; double f = 0;
		if (!cv_scalar(NB(n), it, &v, &f, env, depth)) return 0;
		if (v >= types.v[t].count) const_fail(n, "no variant has this tag number");
		cv_tag(bytes + off, t, (u32)v); return 1;
	}
	if (it == t) return constant_bytes_env(NB(n), t, bytes, off, relocs, env, depth);
	int inum = type_is_num(it) || ik == TY_BOOL, tnum = type_is_num(t) || k == TY_BOOL;
	if (inum && tnum) {
		u8 raw[16] = {0}; ConstRelocs none = {0};
		int ok = constant_bytes_env(NB(n), it, raw, 0, &none, env, depth);
		free(none.v);
		if (!ok) return 0;
		int checked = NX(n) == CAST_CHECKED && !gen_unchecked;
		if (k == TY_BOOL) { bytes[off] = type_is_float(it) ? cv_float(raw, it) != 0 : cv_int(raw, it) != 0; return 1; }
		if (ik != TY_BOOL && (type_is_float(it) || type_is_float(t))) {
			/* a float on one side: the value converted, as the cast converts it at run time */
			if (!constant_convert(raw, it, t, checked, bytes + off)) const_fail(n, "the value does not fit the cast's type");
			return 1;
		}
		u64 v = cv_int(raw, it);
		if (type_is_float(t)) { cv_put_float(bytes + off, t, (double)v); return 1; }
		if (checked && !cv_fits(v, ik != TY_BOOL && type_is_signed(it), t)) const_fail(n, "the value does not fit the cast's type");
		cv_put_int(bytes + off, t, v); return 1;
	}
	/* int(Kind.Walk), int(kind): the tag number */
	if (type_is_int(t) && (types.v[it].flags & TF_VARIANT)) { cv_put_int(bytes + off, t, types.v[it].b); return 1; }
	if (type_is_int(t) && type_payloadless(it)) {
		ConstVal v;
		if (!cv_eval(NB(n), it, &v, env, depth)) return 0;
		cv_put_int(bytes + off, t, cv_tag_at(v.bytes, it));
		cv_free(&v); return 1;
	}
	if (ip && (tp || tsize(t) == 8)) return constant_bytes_env(NB(n), it, bytes, off, relocs, env, depth);   /* the address as it is */
	if (tp && type_is_int(it)) {
		u64 v = 0; double f = 0;
		if (!cv_scalar(NB(n), it, &v, &f, env, depth)) return 0;
		memcpy(bytes + off, &v, 8); return 1;
	}
	return 0;
}
/* an arm of a value if: an expression, or a block that is one expression */
static int const_arm(u32 arm, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	if (arm == NONE) return 0;
	if (NK(arm) == N_BLOCK) {
		if (NB(arm) != 1 || NK(extra.v[NA(arm)]) != N_EXPRSTMT) return 0;
		arm = NA(extra.v[NA(arm)]);
	}
	return constant_bytes_env(arm, t, bytes, off, relocs, env, depth);
}
static void const_env_pop(ConstEvalEnv *env, int mark) { while (env->n > mark) cv_free(&env->vars[--env->n].val); }
/* a statement of a function run at compile time: 0 it cannot be, 1 it returned (the value is at bytes + off), 2 go on */
static int const_run(u32 st, TypeId ret, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	if (st == NONE) return 2;
	switch (NK(st)) {
	case N_BLOCK: {
		int mark = env->n, r = 2;
		for (u32 i = 0; i < NB(st) && r == 2; i++) r = const_run(extra.v[NA(st) + i], ret, bytes, off, relocs, env, depth);
		const_env_pop(env, mark);
		return r;
	}
	case N_LET: {
		if (env->n >= 32) return 0;
		ConstVal v;
		if (!cv_eval(NA(st), decls.v[node_ref[st]].type, &v, env, depth)) return 0;
		env->vars[env->n].decl = node_ref[st]; env->vars[env->n++].val = v;
		return 2;
	}
	case N_EXPRSTMT:
		if (NK(NA(st)) != N_IF) return 2;   /* a call for its checks alone: it has no value and no effect */
		st = NA(st);
		/* fallthrough */
	case N_IF: {
		u32 then = extra.v[NB(st)], els = extra.v[NB(st) + 1], arm;
		if (node_cfl[st] & (C_IF_THEN | C_IF_ELSE)) arm = (node_cfl[st] & C_IF_THEN) ? then : els;
		else {
			u64 c = 0; double f = 0;
			if (!cv_scalar(NA(st), TYPE_BOOL, &c, &f, env, depth)) return 0;
			arm = c ? then : els;
		}
		return const_run(arm, ret, bytes, off, relocs, env, depth);
	}
	case N_RETURN:
		if (NA(st) == NONE) return 1;
		return constant_bytes_env(NA(st), ret, bytes, off, relocs, env, depth) ? 1 : 0;
	}
	return 0;
}
/* a call of a plain function: its body run on constant arguments */
static int const_call_fn(u32 n, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	u32 d = node_ref[n];
	if (d == NONE || d >= decls.n || decls.v[d].kind != D_FN || depth >= 32) return 0;
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[n], body = extra.v[NA(decls.v[d].node) + 3];
	if (s->np > 32 || rec == NONE || body == NONE) return 0;
	ConstEvalEnv *child = xcalloc(sizeof *child);
	int ok = 1;
	for (u32 i = 0; i < s->np && ok; i++) {
		SigParam *sp = &sparams.v[s->pstart + i];
		u32 a = extra.v[rec + i]; TypeId pt = sp->type;
		ConstVal v = cv_new(pt);
		if (TK(pt) == TY_SLICE && (node_cfl[a] & C_ADDR)) {   /* an Array, a [N]T or a Str given for a view */
			ConstVal whole;
			ok = cv_eval_node(a, &whole, env, depth);
			if (ok) { ok = convert_const_bytes(whole.bytes, &whole.relocs, node_type[a], pt, v.bytes, 0, &v.relocs); cv_free(&whole); }
		} else ok = constant_bytes_env(a, pt, v.bytes, 0, &v.relocs, env, depth);
		child->vars[child->n].decl = sp->decl; child->vars[child->n++].val = v;
	}
	if (ok) ok = const_run(body, s->ret, bytes, off, relocs, child, depth + 1) == 1;
	const_env_pop(child, 0);
	free(child);
	return ok;
}
static int const_call(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	u32 cfl = node_cfl[n];
	if (cfl & C_BUILTIN) {
		u32 rec = node_aux[n];
		const u32 *A = &extra.v[rec + 1];
		switch (node_ref[n]) {
		case BI_BUILD_FLAG: bytes[off] = (u8)build_flag_call(n); return 1;
		case BI_SOME:
			if (type_opt_niche(t)) return constant_bytes_env(A[0], types.v[t].a, bytes, off, relocs, env, depth);
			cv_tag(bytes + off, t, 1);
			return constant_bytes_env(A[0], types.v[t].a, bytes, off + types.v[t].payload_off, relocs, env, depth);
		case BI_MIN: case BI_MAX: case BI_ABS: case BI_CLAMP: {
			u64 v[3] = {0}; double f[3] = {0};
			u32 na = node_ref[n] == BI_ABS ? 1 : node_ref[n] == BI_CLAMP ? 3 : 2;
			int fl = type_is_float(t), sg = type_is_signed(t);
			for (u32 i = 0; i < na; i++) if (!cv_scalar(A[i], t, &v[i], &f[i], env, depth)) return 0;
			#define CV_LT(x, y) (fl ? f[x] < f[y] : sg ? (i64)v[x] < (i64)v[y] : v[x] < v[y])
			int pick = 0;
			if (node_ref[n] == BI_MIN) pick = CV_LT(0, 1) ? 0 : 1;
			else if (node_ref[n] == BI_MAX) pick = CV_LT(0, 1) ? 1 : 0;
			else if (node_ref[n] == BI_CLAMP) pick = CV_LT(0, 1) ? 1 : CV_LT(2, 0) ? 2 : 0;
			else if (fl) { if (f[0] < 0) f[0] = -f[0]; }
			else if (sg && (i64)v[0] < 0) {
				i64 min = type_bits(t) == 64 ? INT64_MIN : -(1ll << (type_bits(t) - 1));
				if ((i64)v[0] == min && !gen_unchecked) const_fail(n, "integer overflow");
				v[0] = 0ull - v[0];
			}
			#undef CV_LT
			if (fl) cv_put_float(bytes + off, t, f[pick]); else cv_put_int(bytes + off, t, v[pick]);
			return 1;
		}
		case BI_PTR: case BI_LEN: {
			TypeId at = node_type[A[0]];
			if (TK(at) == TY_FIXED) { u64 len = types.v[at].b; memcpy(bytes + off, &len, 8); return 1; }
			ConstVal whole;
			if (!cv_eval_node(A[0], &whole, env, depth)) return 0;
			if (node_ref[n] == BI_PTR) { memcpy(bytes + off, whole.bytes, 8); cr_copy(relocs, &whole.relocs, 0, 8, off); }
			else memcpy(bytes + off, whole.bytes + 8, 8);
			cv_free(&whole); return 1;
		}
		case BI_FROM_PTR:
			return constant_bytes_env(A[0], vtype(A[0]), bytes, off, relocs, env, depth) &&
				constant_bytes_env(A[1], TYPE_INT, bytes, off + 8, relocs, env, depth);
		}
		return 0;
	}
	if (cfl & (C_FNCALL | C_BLOCKCALL | C_INLINE)) return 0;
	if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE) return 0;   /* a literal: const_node_bytes laid it out */
	return const_call_fn(n, bytes, off, relocs, env, depth);
}

/* n as a value of type t at bytes + off: the node in its own type, then the conversions on the way to t */
static int constant_bytes_env(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	if (n == NONE || NK(n) == N_NONE) return 1;
	if (is_scalar(t) && const_number(n, t, bytes + off)) return 1;
	TypeId nt = node_type[n], vt = vtype(n);
	int first = vt != nt, then = const_conv_real(vt, t);
	if (!first && !then) return const_node_bytes(n, t, bytes, off, relocs, env, depth);
	ConstVal a;
	if (!cv_eval_node(n, &a, env, depth)) return 0;
	int ok;
	if (first && then) {
		ConstVal b = cv_new(vt);
		ok = convert_const_bytes(a.bytes, &a.relocs, nt, vt, b.bytes, 0, &b.relocs) &&
			convert_const_bytes(b.bytes, &b.relocs, vt, t, bytes, off, relocs);
		cv_free(&b);
	} else ok = convert_const_bytes(a.bytes, &a.relocs, nt, first ? vt : t, bytes, off, relocs);
	cv_free(&a);
	return ok;
}
/* n laid out as t, its own type or another name of the same layout */
static int const_node_bytes(u32 n, TypeId t, u8 *bytes, u32 off, ConstRelocs *relocs, ConstEvalEnv *env, int depth) {
	if (n == NONE || NK(n) == N_NONE) return 1;
	int k = TK(t);
	if ((node_cfl[n] & C_FOLD) && is_scalar(t)) return const_number(n, t, bytes + off);
	if (NK(n) == N_UNSAFE || NK(n) == N_NAMED || NK(n) == N_MARK) return constant_bytes_env(NA(n), t, bytes, off, relocs, env, depth);
	if ((NK(n) == N_IDENT || NK(n) == N_QUAL) && !(node_cfl[n] & (C_FOLD | C_FNADDR))) {
		u32 d = node_ref[n];
		if (env) for (int i = 0; i < env->n; i++) if (env->vars[i].decl == d) {
			ConstVal *v = &env->vars[i].val;
			u32 size = v->size < tsize(t) ? v->size : tsize(t);
			memcpy(bytes + off, v->bytes, size); cr_copy(relocs, &v->relocs, 0, size, off);
			return 1;
		}
		if (d != NONE && decls.v[d].kind == D_STATIC && !(decls.v[d].flags & DF_MUT))
			return constant_bytes_env(NA(decls.v[d].node), t, bytes, off, relocs, NULL, depth);
		return 0;
	}
	if (NK(n) == N_SIZEOF && !(node_cfl[n] & C_FOLD)) { u64 v = node_aux[n]; memcpy(bytes + off, &v, tsize(t)); return 1; }
	if (NK(n) == N_EMBED) {
		if (k != TY_SLICE) return 0;
		u32 size; ConstReloc r = {off, embed_sym(NA(n), &size)}; vpush(*relocs, r);
		u64 len = size; memcpy(bytes + off + 8, &len, 8);
		return 1;
	}
	if (NK(n) == N_STR) {
		if (k != TY_STR && k != TY_STRING) return 0;
		ConstReloc r = {off, str_sym(NA(n))}; vpush(*relocs, r);
		u64 len = str_len(NA(n)); memcpy(bytes + off + 8, &len, 8);
		if (k == TY_STRING) memcpy(bytes + off + 16, &len, 8);
		return 1;
	}
	if ((node_cfl[n] & C_FNADDR) && node_ref[n] != NONE) {
		ConstReloc r = {off, decl_sym(node_ref[n])}; vpush(*relocs, r); return 1;
	}
	if (k == TY_STRUCT && ((NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && !(node_cfl[n] & C_BUILTIN)) || NK(n) == N_ANONLIT)) {
		for (u32 i = 0; i < types.v[t].count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (!constant_bytes_env(extra.v[node_aux[n] + i], f.type, bytes, off + f.offset, relocs, env, depth)) return 0;
		}
		return 1;
	}
	if (k == TY_ENUM && TK(node_type[n]) == TY_STRUCT && (types.v[node_type[n]].flags & TF_VARIANT)) {
		u32 tag = types.v[node_type[n]].b; memcpy(bytes + off, &tag, type_tag_size(t));   /* little-endian: the low byte first */
		return const_node_bytes(n, node_type[n], bytes, off + types.v[t].payload_off, relocs, env, depth);
	}
	if (NK(n) == N_TYPEREF) return (types.v[node_type[n]].flags & TF_VARIANT) && types.v[node_type[n]].count == 0;
	if (NK(n) == N_CAST) return const_cast(n, t, bytes, off, relocs, env, depth);
	if (k == TY_SLICE && NK(n) == N_ARRAYLIT && !NB(n)) return 1;   /* the zero slice header */
	if (k == TY_SLICE && !types.v[t].b && (NK(n) == N_ARRAYLIT || NK(n) == N_FIXEDLIT)) {
		/* a list given for a []T: its elements are data of their own, and the view points at them */
		tyg_sym sym = array_literal_data(n, env, depth, 0); if (sym == TYG_NO_SYM) return 0;
		ConstReloc r = {off, sym}; vpush(*relocs, r);
		u64 len = NK(n) == N_FIXEDLIT ? types.v[node_type[n]].b : NB(n); memcpy(bytes + off + 8, &len, 8); return 1;
	}
	if ((k == TY_ARRAY || k == TY_FIXED) && (NK(n) == N_ARRAYLIT || NK(n) == N_FIXEDLIT)) {
		if (k == TY_ARRAY) {
			if (NK(n) == N_ARRAYLIT && !NB(n)) return 1;   /* [] is the null Array: a push then allocates, as on a fresh one */
			tyg_sym sym = array_literal_data(n, env, depth, 1); if (sym == TYG_NO_SYM) return 0;
			ConstReloc r = {off, sym}; vpush(*relocs, r);
			u64 len = NB(n); memcpy(bytes + off + 8, &len, 8); memcpy(bytes + off + 16, &len, 8); return 1;
		}
		u32 first = NA(n), cnt = NB(n); int fill = 0;
		TypeId et = types.v[t].a;
		if (NK(n) == N_FIXEDLIT) { u32 rec = NB(n); fill = extra.v[rec] == 0; cnt = types.v[t].b; first = rec + 2; }
		if (fill) et = fill_unit(n, &cnt);
		u32 es = tsize(et);
		if (fill && cnt) {   /* one value, copied: a [65536]u8(fill = 0) is not 65536 evaluations */
			ConstVal one;
			if (!cv_eval(extra.v[first], et, &one, env, depth)) return 0;
			for (u32 i = 0; i < cnt && es; i++) { memcpy(bytes + off + i * es, one.bytes, es); cr_copy(relocs, &one.relocs, 0, es, off + i * es); }
			cv_free(&one); return 1;
		}
		for (u32 i = 0; i < cnt; i++)
			if (!constant_bytes_env(extra.v[first + i], types.v[t].a, bytes, off + i * es, relocs, env, depth)) return 0;
		return 1;
	}
	switch (NK(n)) {
	case N_UN: if (!(node_cfl[n] & C_FOLD) && (type_is_num(t) || k == TY_BOOL) && const_unary(n, t, bytes + off, env, depth)) return 1; break;
	case N_BIN: if (!(node_cfl[n] & C_FOLD) && (type_is_num(t) || k == TY_BOOL)) return const_binary(n, t, bytes + off, env, depth); break;
	case N_IF: {
		u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
		if (node_cfl[n] & C_IF_THEN) return const_arm(then, t, bytes, off, relocs, env, depth);
		if (node_cfl[n] & C_IF_ELSE) return const_arm(els, t, bytes, off, relocs, env, depth);
		u64 c = 0; double f = 0;
		if (!cv_scalar(NA(n), TYPE_BOOL, &c, &f, env, depth)) return 0;
		return const_arm(c ? then : els, t, bytes, off, relocs, env, depth);
	}
	case N_BLOCK: return const_arm(n, t, bytes, off, relocs, env, depth);
	case N_FIELDX: case N_INDEX: {
		u32 base = NA(n); TypeId bt = node_type[base];
		ConstVal whole; u32 at;
		if (NK(n) == N_INDEX) {
			u64 i = 0; double f = 0;
			if (TK(bt) != TY_FIXED || !cv_scalar(NB(n), vtype(NB(n)), &i, &f, env, depth)) return 0;
			if (i >= types.v[bt].b) const_fail(n, "index out of range");
			at = (u32)i * tsize(types.v[bt].a);
		} else at = field_off(n);
		if (!cv_eval_node(base, &whole, env, depth)) return 0;
		int ok = at + tsize(t) <= whole.size;
		if (ok) { memcpy(bytes + off, whole.bytes + at, tsize(t)); cr_copy(relocs, &whole.relocs, at, at + tsize(t), off); }
		cv_free(&whole); return ok;
	}
	case N_CALL: case N_DOTCALL: return const_call(n, t, bytes, off, relocs, env, depth);
	}
	if (!is_scalar(t)) return 0;
	return const_number(n, t, bytes + off);
}
/* the elements of a constant [a, b, c], [N]T[a, b, c] or [N]T(fill = x) as static data: writable behind an Array,
   whose holder may be mutable, read-only behind a []T */
static tyg_sym array_literal_data(u32 n, ConstEvalEnv *env, int depth, int writable) {
	TypeId et = types.v[node_type[n]].a; u32 count = NB(n), es = tsize(et), first = NA(n); int fill = 0;
	if (NK(n) == N_FIXEDLIT) { u32 rec = NB(n); fill = extra.v[rec] == 0; count = types.v[node_type[n]].b; first = rec + 2; }
	if (fill) { et = fill_unit(n, &count); es = tsize(et); }
	u8 *bytes = xcalloc((size_t)count * es + 1); ConstRelocs relocs = {0};
	for (u32 i = 0; i < count; i++)
		if (!constant_bytes_env(extra.v[first + (fill ? 0 : i)], et, bytes, i * es, &relocs, env, depth)) { free(bytes); free(relocs.v); return TYG_NO_SYM; }
	char name[64]; snprintf(name, sizeof name, ".Larray_%u_%u", n, literal_serial++);
	tyg_sym sym = tyg_symbol(out_module, name, 0);
	tyg_data(out_module, sym, writable ? TYG_SECTION_DATA : TYG_SECTION_RODATA, bytes, count && es ? count * es : 1, talign(et));
	for (u32 i = 0; i < relocs.n; i++) tyg_data_reloc(out_module, sym, relocs.v[i].offset, 8, relocs.v[i].target, 0);
	free(relocs.v); free(bytes); return sym;
}

/* ---- gen_expr: one case per node kind ---- */

static GenValue gen_expr_any(u32 n);
/* a ?*T is a pointer in a register; the code that builds a ?T builds it in memory, whatever T is */
static GenValue gen_expr(u32 n) {
	if ((NF(n) & F_DUMP) || (node_cfl[n] & (C_OPTCMP | C_CAPTURE))) range_store_barrier(NONE);
	GenValue g = gen_expr_any(n);
	if (g.mem && !g.dead && type_opt_niche(node_type[n])) return gv_val(tyg_load(proc, TYG_PTR, g.addr));
	return g;
}
static GenValue gen_expr_any(u32 n) {
	if (UNLIKELY(NF(n) & F_DUMP) && n != dump_busy) return gen_dumped(n, NULL);
	if (node_cfl[n] & (C_FOLD | C_CAPTURE)) {
		if ((node_cfl[n] & C_CAPTURE) && n != acap_inside) return gen_expr_kept(n);
		if (node_cfl[n] & C_FOLD) {
			TypeId t = node_type[n];
			if (type_is_float(t)) { double d; memcpy(&d, &nums.v[node_aux[n]], 8); return gv_val(tyg_fconst(proc, scalar_of(t), d)); }
			return gv_val(tyg_iconst(proc, scalar_of(t), (i64)nums.v[node_aux[n]]));
		}
	}
	switch (NK(n)) {
	case N_INT: {
		u64 v = nums.v[NA(n)];
		TypeId t = node_type[n];
		if (type_is_float(t)) return gv_val(tyg_fconst(proc, scalar_of(t), (double)v));
		return gv_val(tyg_iconst(proc, scalar_of(t), (i64)v));
	}
	case N_FLOAT: { double d; memcpy(&d, &nums.v[NA(n)], 8); return gv_val(tyg_fconst(proc, scalar_of(node_type[n]), d)); }
	case N_CHAR: return gv_val(tyg_iconst(proc, TYG_I8, (i64)nums.v[NA(n)]));
	case N_BOOL: return gv_val(tyg_iconst(proc, TYG_I8, NX(n)));
	case N_NONE: { tyg_addr a = temp(node_type[n]); tyg_zero(proc, a, tsize(node_type[n])); return gv_mem(a); }
	case N_STR: return gen_strlit(NA(n));
	case N_EMBED: {
		u32 len; tyg_sym sym = embed_sym(NA(n), &len);
		tyg_addr a = temp(node_type[n]);
		tyg_store(proc, a, tyg_addr_of(proc, tyg_at_sym(sym, 0)));
		tyg_store(proc, addr_off(a, 8), int_const(len));
		return gv_mem(a);
	}
	case N_IDENT: case N_QUAL:
		if (node_cfl[n] & C_FNADDR) return gv_val(tyg_addr_of(proc, tyg_at_sym(decl_sym(node_ref[n]), 0)));
		if (dstore[node_ref[n]].kind == ST_SCALAR) return gv_val((tyg_val)dstore[node_ref[n]].base);
		return load(gen_place(n), node_type[n]);
	case N_FIELDX: case N_INDEX: case N_DEREF: return load(gen_place(n), node_type[n]);
	case N_ADDR: {
		u32 in = NA(n);
		if ((node_cfl[n] & C_TEMP) || !gen_is_place(in)) return gv_val(tyg_addr_of(proc, to_mem(gen_value(in), vtype(in))));
		return gv_val(tyg_addr_of(proc, gen_place(in)));
	}
	case N_MARK: return gen_value(NA(n));
	case N_UN: {
		TypeId t = node_type[n];
		/* a negative literal is a constant, so -128 as i8 never goes through -MIN */
		if (NX(n) == T_MINUS && NK(NA(n)) == N_INT && type_is_int(t) && !(node_cfl[NA(n)] & C_CONV))
			return gv_val(tyg_iconst(proc, scalar_of(t), (i64)(0 - nums.v[NA(NA(n))])));
		GenValue a = gen_value(NA(n));
		if (NX(n) == T_MINUS) {
			if (type_is_int(t) && type_is_signed(t) && !gen_unchecked) {
				/* -MIN does not fit */
				i64 min = type_bits(t) == 64 ? INT64_MIN : -(1ll << (type_bits(t) - 1));
				check_or_panic(tyg_cmp(proc, TYG_NE, a.val, tyg_iconst(proc, scalar_of(t), min)), NT(n), "integer overflow");
			}
			return gv_val(tyg_un(proc, type_is_float(t) ? TYG_FNEG : TYG_NEG, a.val));
		}
		if (NX(n) == T_NOT) return gv_val(tyg_bin(proc, TYG_XOR, a.val, tyg_iconst(proc, TYG_I8, 1)));
		return gv_val(tyg_un(proc, TYG_NOT, a.val));
	}
	case N_BIN: return gen_bin(n);
	case N_CALL: case N_DOTCALL: return gen_call(n);
	case N_TYPEREF: { tyg_addr a = temp(node_type[n]); return gv_mem(a); }
	case N_BLOCKEXPR: return gen_block_value(extra.v[NA(n) + 1]);   /* a block expression */
	case N_IF: return gen_if(n, 1);
	case N_IFAS: return gen_ifas(n, 1);
	case N_IS: {   /* x as V: the tag compared, nothing bound */
		TypeId u;
		tyg_addr ua = scrut_addr(NB(n), &u);
		return gv_val(tyg_cmp(proc, TYG_EQ, tag_load(ua, u), tyg_iconst(proc, TYG_I32, node_aux[n])));
	}
	case N_IFLET: return gen_iflet(n, 1);
	case N_MATCH: return gen_match(n, 1);
	case N_ORELSE: return gen_orelse(n);
	case N_FIXEDLIT: case N_ARRAYLIT: {
		TypeId t = node_type[n], et = types.v[t].a;
		if (TK(t) == TY_FIXED) {
			tyg_addr a = temp(t);
			u32 es = tsize(et);
			u32 first, cnt; int fill = 0;
			if (NK(n) == N_FIXEDLIT) { u32 rec = NB(n); fill = extra.v[rec] == 0; cnt = extra.v[rec + 1]; first = rec + 2; }
			else { cnt = NB(n); first = NA(n); }
			if (fill) {
				u32 e = extra.v[first], total;
				et = fill_unit(n, &total); es = tsize(et);
				if (!es) { gen_value(e); return gv_mem(a); }
				if (NK(e) == N_INT && nums.v[NA(e)] == 0 && is_scalar(et) && !type_is_float(et)) { tyg_zero(proc, a, tsize(t)); return gv_mem(a); }
				GenValue v = gen_value(e);
				tyg_local il = tyg_local_new(proc, 8, 8);
				tyg_store(proc, tyg_at_local(il, 0), int_const(0));
				tyg_block head = tyg_block_new(proc), body = tyg_block_new(proc), done = tyg_block_new(proc);
				tyg_jump(proc, head);
				tyg_block_set(proc, head);
				tyg_branch(proc, tyg_cmp(proc, TYG_SLT, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(total)), body, done);
				tyg_block_set(proc, body);
				tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
				store(tyg_at_val(tyg_ptr_add(proc, tyg_addr_of(proc, a), tyg_bin(proc, TYG_MUL, iv, int_const(es))), 0), v, et);
				tyg_store(proc, tyg_at_local(il, 0), tyg_bin(proc, TYG_ADD, iv, int_const(1)));
				tyg_jump(proc, head);
				tyg_block_set(proc, done);
				return gv_mem(a);
			}
			for (u32 i = 0; i < cnt; i++) {
				GenValue v = gen_value(extra.v[first + i]);
				if (es) store(addr_off(a, (i64)i * es), v, et);
			}
			return gv_mem(a);
		}
		u32 cnt = NB(n);
		tyg_addr a = temp(t);
		if (!cnt) {   /* [] has no backing storage until the first allocation. */
			tyg_zero(proc, a, tsize(t));
			return gv_mem(a);
		}
		tyg_sym data = array_literal_data(n, NULL, 0, 1);
		if (data == TYG_NO_SYM) {
			fprintf(stderr, "%s:%lld: internal: nonconstant Array literal requires a fixed array type\n", mods.v[toks.v[NT(n)].mod].path, (long long)line_of(NT(n)));
			abort();
		}
		tyg_store(proc, a, tyg_addr_of(proc, tyg_at_sym(data, 0)));
		tyg_store(proc, addr_off(a, 8), int_const(cnt));
		tyg_store(proc, addr_off(a, 16), int_const(cnt));
		return gv_mem(a);
	}
	case N_ANONLIT: {
		TypeId t = node_type[n];
		tyg_addr a = temp(t);
		if (tsize(t)) tyg_zero(proc, a, tsize(t));
		gen_field_inits(t, a, node_aux[n]);
		return gv_mem(a);
	}
	case N_CAST: {
		GenValue v = gen_value(NB(n));
		TypeId from = vtype(NB(n)), to = node_type[n];
		if (NX(n) == CAST_BITS) {
			tyg_scalar fs = scalar_of(from), ts = scalar_of(to);
			if (fs == ts) return v;
			if (fs == TYG_PTR) {
				tyg_val iv = tyg_convert(proc, TYG_PTRTOINT, TYG_I64, v.val);
				return gv_val(ts == TYG_F64 ? tyg_convert(proc, TYG_BITCAST, ts, iv) : iv);
			}
			if (ts == TYG_PTR) {
				tyg_val iv = fs == TYG_F64 ? tyg_convert(proc, TYG_BITCAST, TYG_I64, v.val) : v.val;
				return gv_val(tyg_convert(proc, TYG_INTTOPTR, TYG_PTR, iv));
			}
			int ff = fs == TYG_F32 || fs == TYG_F64, tf = ts == TYG_F32 || ts == TYG_F64;
			if (ff != tf) return gv_val(tyg_convert(proc, TYG_BITCAST, ts, v.val));
			return v;
		}
		if (NX(n) == CAST_TAG && TK(from) == TY_ENUM) return gv_val(num_convert(tag_load(v.addr, from), TYPE_I32, to));   /* #tag(x) */
		if (type_payloadless(from)) return gv_val(num_convert(tag_load(v.addr, from), TYPE_I32, to));
		/* int(Color.Green): the tag is known */
		if ((types.v[from].flags & TF_VARIANT) && type_is_int(to))
			return gv_val(num_convert(tyg_iconst(proc, TYG_I32, types.v[from].b), TYPE_I32, to));
		if (NX(n) == CAST_VARIANT) {   /* Color(n): checked, in every build, as a variant past the end has no meaning */
			tyg_val x = num_convert(v.val, from, TYPE_INT);
			check_or_panic(tyg_cmp(proc, TYG_ULT, x, int_const((i64)types.v[to].count)), NT(n), "no variant has this tag number");
			tyg_addr r = temp(to);
			tag_store_val(r, to, tyg_convert(proc, TYG_TRUNC, TYG_I32, x));
			return gv_mem(r);
		}
		/* u8(x) checks unless --unchecked; #cast never does: it keeps the low bits on purpose */
		if (NX(n) == CAST_CHECKED && !gen_unchecked && type_is_num(from) && type_is_int(to)) cast_check(v.val, from, to, NT(n));
		if (NX(n) == CAST_CHECKED && !gen_unchecked && TK(from) == TY_F64 && TK(to) == TY_F32) {
			/* a finite value past f32's range; NaN and infinity carry over */
			tyg_val x = v.val;
			tyg_val ax = tyg_select(proc, tyg_cmp(proc, TYG_FLT, x, tyg_fconst(proc, TYG_F64, 0)), tyg_un(proc, TYG_FNEG, x), x);
			tyg_val inf = tyg_fconst(proc, TYG_F64, (double)INFINITY);
			tyg_val bad = tyg_bin(proc, TYG_AND, tyg_cmp(proc, TYG_FGT, ax, tyg_fconst(proc, TYG_F64, 3.4028234663852886e38)), tyg_cmp(proc, TYG_FLT, ax, inf));
			check_or_panic(tyg_cmp(proc, TYG_EQ, bad, tyg_iconst(proc, TYG_I8, 0)), NT(n), "f32(x): the value does not fit");
		}
		return gv_val(num_convert(v.val, from, to));
	}
	case N_CALLER_LOCATION: {
		/* a default argument: here_tok is the call it fills in */
		u32 t = here_tok != NONE ? here_tok : NT(n);
		tyg_addr a = temp(sourceloc_type);
		GenValue s = gen_strlit(file_str(t));
		tyg_copy(proc, addr_off(a, (i64)sourceloc_file_off), s.addr, 16);
		tyg_store(proc, addr_off(a, (i64)sourceloc_line_off), int_const(line_of(t)));
		return gv_mem(a);
	}
	case N_SIZEOF: return gv_val(int_const(node_aux[n]));
	case N_ALLOC: case N_UNSAFE: return gen_value(NA(n));

	}
	fprintf(stderr, "internal: cannot generate node kind %d\n", NK(n));
	abort();
}

/* ---- clone(allocator, x): a table describing the type for rt_deep_copy (format in rt/rt.c) ---- */
enum { DC_BYTE_TAG = 0x80000000u };   /* in an enum's poff word: the tag is one byte, not four */
enum { DC_NONE = 0xFFFFFFFFu, DC_STR = 1, DC_STRING, DC_ARRAY, DC_MAP, DC_STRUCT, DC_ENUM, DC_MAYBE, DC_FIXED, DC_PTR };

/* Does the clone walk this value to allocate a buffer or record a copied pointer? */
static int deep_needed(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_STR: case TY_STRING: case TY_ARRAY: case TY_MAP: return 1;
	case TY_PTR: case TY_SLICE: case TY_CHANNEL: return !gen_release && !build_wasm;
	case TY_THREAD: return 0;
	case TY_OPT: case TY_FIXED: return deep_needed(ty->a);
	case TY_RESULT: return deep_needed(ty->a) || deep_needed(ty->b);
	case TY_STRUCT:
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}

typedef struct { u32 *w; u32 n, cap; TypeId *ty; u32 *at; u32 nty; } DeepTab;
static void dt_put(DeepTab *d, u32 x) {
	if (d->n == d->cap) {
		d->cap = d->cap ? d->cap * 2 : 64;
		d->w = xrealloc(d->w, d->cap * sizeof *d->w);
	}
	d->w[d->n++] = x;
}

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
	case TY_MAP: {
		TypeId vt = ty->b;
		dt_put(d, DC_MAP); dt_put(d, 0); dt_put(d, tsize(vt)); dt_put(d, 0);
		u32 k = deep_needed(ty->a) ? dt_node(d, ty->a) : DC_NONE;
		d->w[at + 1] = k;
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
	case TY_ENUM: case TY_ERRSET: {
		u32 n = 0;
		for (u32 i = 0; i < ty->count; i++) if (deep_needed(tfields.v[ty->fields + i].type)) n++;
		dt_put(d, DC_ENUM); dt_put(d, ty->payload_off | (type_tag_size(t) == 1 ? DC_BYTE_TAG : 0)); dt_put(d, n);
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
		/* an enum node: tag 0 is ok (a), tag 1 is err (b) */
		TypeId pt[2] = { ty->a, ty->b };
		u32 n = deep_needed(pt[0]) + deep_needed(pt[1]);
		dt_put(d, DC_ENUM); dt_put(d, ty->payload_off | DC_BYTE_TAG); dt_put(d, n);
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
		if (type_opt_niche(t)) { dt_put(d, DC_PTR); break; }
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
		tyg_sym sym = tyg_symbol(out_module, name, 0);
		tyg_data(out_module, sym, TYG_SECTION_RODATA, d.w, d.n * 4, 4);   /* tinygen keeps the buffer; d.w is never freed */
		free(d.ty); free(d.at);
		deep_syms[t] = sym;
	}
	return tyg_addr_of(proc, tyg_at_sym(deep_syms[t], 0));
}
static i64 deep_root(TypeId t) { (void)t; return 0; }

/* ---- a Map key compared part by part: a table for rt's key_hash and key_eq (format in rt/rt.c) ---- */
enum { KT_STR = 1, KT_BYTES, KT_STRUCT, KT_ENUM, KT_MAYBE, KT_FIXED, KT_CALL };

/* the key_ops triple of a key part compared by its op::eq and hashed by its op::hash, or -1 */
static int key_impl_index(TypeId t) {
	for (u32 k = 0; k < key_ops.n; k += 3) if (key_ops.v[k] == t) return (int)(k / 3);
	return -1;
}

/* are a key's bytes its value? No text, no payload whose size varies, no padding: then rt compares the bytes */
static int key_flat(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_BOOL: case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_U8: case TY_U16: case TY_U32: case TY_U64:
	case TY_F32: case TY_F64: case TY_PTR: case TY_FNPTR: return 1;
	case TY_OPT: return type_opt_niche(t);
	case TY_ENUM: return type_payloadless(t) && key_impl_index(t) < 0;
	case TY_FIXED: return key_flat(ty->a);
	case TY_STRUCT: {
		if (key_impl_index(t) >= 0) return 0;
		u32 sum = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TypeId ft = tfields.v[ty->fields + i].type;
			if (!key_flat(ft)) return 0;
			sum += tsize(ft);
		}
		return sum == ty->size;
	}
	}
	return 0;
}

/* the node for type t, its parts after it; nodes are not shared, as a key holds no cycle by value. A part
   with an op::eq is a call node whose second word the caller points at its two function addresses */
static u32 kt_node(DeepTab *d, VecU32 *calls, TypeId t) {
	u32 at = d->n;
	Type *ty = &types.v[t];
	if (key_flat(t)) { dt_put(d, KT_BYTES); dt_put(d, tsize(t)); return at; }
	int op = key_impl_index(t);
	if (op >= 0) { dt_put(d, KT_CALL); dt_put(d, 0); vpush(*calls, at); vpush(*calls, (u32)op); return at; }
	switch (ty->kind) {
	case TY_STR: case TY_STRING: dt_put(d, KT_STR); break;
	case TY_STRUCT: {
		u32 n = 0;
		for (u32 i = 0; i < ty->count; i++) if (tsize(tfields.v[ty->fields + i].type)) n++;
		dt_put(d, KT_STRUCT); dt_put(d, n);
		for (u32 i = 0; i < 2 * n; i++) dt_put(d, 0);
		u32 k = 0;
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (!tsize(f.type)) continue;
			u32 e = kt_node(d, calls, f.type);
			d->w[at + 2 + 2 * k] = f.offset; d->w[at + 3 + 2 * k] = e; k++;
		}
		break;
	}
	case TY_ENUM: case TY_ERRSET: case TY_RESULT: {
		/* a T | E is an enum whose tag 0 is the value (a) and tag 1 is the error (b) */
		int result = ty->kind == TY_RESULT;
		u32 count = result ? 2 : ty->count, n = 0;
		TypeId parts[2] = { ty->a, ty->b };
		for (u32 i = 0; i < count; i++) if (tsize(result ? parts[i] : tfields.v[ty->fields + i].type)) n++;
		dt_put(d, KT_ENUM); dt_put(d, ty->payload_off | (result || type_tag_size(t) == 1 ? DC_BYTE_TAG : 0)); dt_put(d, n);
		for (u32 i = 0; i < 2 * n; i++) dt_put(d, 0);
		u32 k = 0;
		for (u32 i = 0; i < count; i++) {
			TypeId vt = result ? parts[i] : tfields.v[types.v[t].fields + i].type;
			if (!tsize(vt)) continue;
			u32 e = kt_node(d, calls, vt);
			d->w[at + 3 + 2 * k] = ty->kind == TY_ERRSET ? types.v[vt].tag : i; d->w[at + 4 + 2 * k] = e; k++;
		}
		break;
	}
	case TY_OPT: {
		dt_put(d, KT_MAYBE); dt_put(d, ty->payload_off); dt_put(d, 0);
		u32 e = kt_node(d, calls, ty->a);
		d->w[at + 2] = e;
		break;
	}
	case TY_FIXED: {
		dt_put(d, KT_FIXED); dt_put(d, ty->b); dt_put(d, tsize(ty->a)); dt_put(d, 0);
		u32 e = kt_node(d, calls, ty->a);
		d->w[at + 3] = e;
		break;
	}
	default: dt_put(d, KT_BYTES); dt_put(d, tsize(t)); break;   /* the checker lets no other kind into a key */
	}
	return at;
}

/* the key table of Map key type t, as read-only data in this module; 0 when rt compares the key's bytes or its text */
static __thread tyg_sym *key_syms; static __thread u32 key_syms_cap;
static tyg_val key_table(TypeId t) {
	if (key_flat(t) || TK(t) == TY_STR || TK(t) == TY_STRING) return tyg_null(proc);
	if (t >= key_syms_cap) {
		u32 nc = t + 256;
		key_syms = xrealloc(key_syms, nc * sizeof *key_syms);
		for (u32 i = key_syms_cap; i < nc; i++) key_syms[i] = TYG_NO_SYM;
		key_syms_cap = nc;
	}
	if (key_syms[t] == TYG_NO_SYM) {
		DeepTab d = {0}; VecU32 calls = {0};
		kt_node(&d, &calls, t);
		/* the call nodes' function addresses, two 8-byte words each, after the nodes */
		if (d.n % 2) dt_put(&d, 0);
		u32 slots = d.n;
		for (u32 i = 0; i < calls.n; i += 2) { d.w[calls.v[i] + 1] = d.n; for (int k = 0; k < 4; k++) dt_put(&d, 0); }
		char name[32]; snprintf(name, sizeof name, ".Lkey%u", t);
		tyg_sym sym = tyg_symbol(out_module, name, 0);
		tyg_data(out_module, sym, TYG_SECTION_RODATA, d.w, d.n * 4, 8);   /* tinygen keeps the buffer; d.w is never freed */
		for (u32 i = 0; i < calls.n; i += 2) {
			i64 off = (i64)(slots + 2 * i) * 4;
			tyg_data_reloc(out_module, sym, off, 8, key_call_sym(calls.v[i + 1], 1), 0);
			tyg_data_reloc(out_module, sym, off + 8, 8, key_call_sym(calls.v[i + 1], 0), 0);
		}
		free(d.ty); free(d.at); free(calls.v);
		key_syms[t] = sym;
	}
	return tyg_addr_of(proc, tyg_at_sym(key_syms[t], 0));
}

static GenValue gen_builtin(u32 n, int bi);
static GenValue gen_inline(u32 call, u32 for_node);
static GenValue gen_block_run(u32 call);

/* ---- calls ---- */

/* Only the argument's own bytes need to stay stable until the call takes its ABI copy. */
static int arg_is_immutable_or_fresh(u32 a) {
	if (TK(node_type[a]) == TY_PTR) return 0;   /* gen_arg can borrow the pointed-to slice header */
	switch (NK(a)) {
	case N_CALL: case N_DOTCALL:
		return !(node_cfl[a] & C_BUILTIN);   /* get and some other builtins can return a place */
	case N_TYPEREF: case N_ANONLIT: case N_STR: case N_EMBED: case N_NONE: case N_ARRAYLIT: case N_FIXEDLIT:
	case N_CALLER_LOCATION: case N_IF: case N_MATCH: case N_IFAS: case N_IFLET: case N_ORELSE:
		return 1;   /* each has a result temporary; a block expression can return its last place */
	}
	while (NK(a) == N_FIELDX && !(node_cfl[a] & C_AUTODEREF)) a = NA(a);
	if ((NK(a) != N_IDENT && NK(a) != N_QUAL) || node_ref[a] == NONE || (node_cfl[a] & C_BUILTIN)) return 0;
	Decl *d = &decls.v[node_ref[a]];
	int ro_local = NK(a) == N_IDENT && (d->kind == D_LOCAL || d->kind == D_PARAM) && (d->flags & DF_RO);
	return (d->kind == D_STATIC || ro_local) && !(d->flags & DF_MUT) && !type_is_nocopy(d->type);
}

/* Walk the evaluated children of known expressions. Calls, writes, moves, casts, blocks
   and unrecognized nodes can all require an earlier argument to be held. */
static int expr_may_mutate(u32 n) {
	if (n == NONE) return 0;
	if (NF(n) & (F_UNSAFEFN | F_DUMP)) return 1;
	u32 a = NA(n), b = NB(n);
	u32 first, count;
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: case N_TYPEREF: case N_SIZEOF: case N_CALLER_LOCATION:
	case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: case N_STR: case N_EMBED: case N_NONE: return 0;
	case N_ADDR: return (NF(n) & F_MUT) || b != 0 || expr_may_mutate(a);   /* &mut or an unresolved &m */
	case N_UN: case N_DEREF: case N_FIELDX: case N_NAMED: case N_ALLOC: case N_LET: case N_ARM:
		return expr_may_mutate(a);
	case N_IS: return expr_may_mutate(b);
	case N_BIN:   /* optional equality can invoke a user-defined equality function */
		return (node_cfl[n] & C_OPTCMP) || expr_may_mutate(a) || expr_may_mutate(b);
	case N_INDEX: {
		TypeId t = node_type[a];
		if (t == NONE) return 1;
		if (TK(t) == TY_PTR) t = types.v[t].a;
		return TK(t) == TY_MAP || expr_may_mutate(a) || expr_may_mutate(b);   /* map keys can have hooks */
	}
	case N_IF: return expr_may_mutate(a) || expr_may_mutate(extra.v[b]) || expr_may_mutate(extra.v[b + 1]);
	case N_ORELSE: return expr_may_mutate(a) || expr_may_mutate(extra.v[b + 2]);
	case N_IFLET:
		if (expr_may_mutate(extra.v[a + 4])) return 1;   /* guard */
		first = a; count = 3; break;   /* value, then, else */
	case N_IFAS:
		if (expr_may_mutate(AS_LET(n)) || expr_may_mutate(a)) return 1;
		first = b + 1; count = 3; break;   /* then, else, guard */
	case N_MATCH:
		if (expr_may_mutate(AS_LET(n)) || expr_may_mutate(a)) return 1;
		first = b + 2; count = extra.v[b + 1]; break;
	case N_FIXEDLIT: first = b + 2; count = extra.v[b + 1]; break;
	case N_ARRAYLIT: case N_ANONLIT: first = a; count = b; break;
	default: return 1;
	}
	for (u32 i = 0; i < count; i++) if (expr_may_mutate(extra.v[first + i])) return 1;
	return 0;
}

static void push_arg(tyg_arg *args, int *na, GenValue g, TypeId t) {
	memset(&args[*na], 0, sizeof args[*na]);
	if (is_scalar(t)) args[*na].val = g.val;
	else args[*na].mem = g.addr;
	(*na)++;
}

/* a call through a *fn value: the callee is any expression of that type, the arguments positional */
static GenValue gen_fnptr_call(u32 n) {
	u32 callee = NA(n);
	TypeId ft = node_type[callee];
	Type *t = &types.v[ft];
	tyg_val fp = gen_value(callee).val;
	u32 rec = node_aux[n], np = t->count > 64 ? 64 : t->count;
	tyg_arg args[64]; int na = 0; GenValue vals[64];
	const tyg_type *ps[64];
	u32 last_mutation = np ? np - 1 : 0;
	while (last_mutation && !expr_may_mutate(extra.v[rec + last_mutation])) last_mutation--;
	for (u32 i = 0; i < np; i++) {
		TypeId pt = tfields.v[t->fields + i].type;
		u32 a = extra.v[rec + i];
		if (ptr_param(a, pt)) vals[i] = gv_val(gen_ptr_arg(a));
		else vals[i] = gen_arg(a, pt);
		if (i < last_mutation && vals[i].mem && !arg_is_immutable_or_fresh(a)) vals[i] = hold(vals[i], pt);
		ps[i] = tgtype(pt);
	}
	for (u32 i = 0; i < np; i++) {
		TypeId pt = tfields.v[t->fields + i].type;
		if (TK(pt) == TY_PTR) { memset(&args[na], 0, sizeof args[na]); args[na++].val = vals[i].val; }
		else push_arg(args, &na, vals[i], pt);
	}
	if (gen_shadow) trace_line(NT(n));
	TypeId rt = t->b;
	tyg_sig *sg = tyg_sig_new(out_module, tgtype(rt), ps, (int)np, rt == TYPE_NEVER ? TYG_SIG_NORETURN : 0);
	tyg_callee c = tyg_indirect(fp);
	if (is_scalar(rt)) return gv_val(tyg_call(proc, sg, c, args, na, NULL, NULL));
	if (rt == TYPE_NOTHING || rt == TYPE_NEVER) {
		tyg_call(proc, sg, c, args, na, NULL, NULL);
		if (rt == TYPE_NEVER) tyg_unreachable(proc);
		return gv_val(0);
	}
	tyg_addr r = temp(rt);
	tyg_call(proc, sg, c, args, na, NULL, &r);
	return gv_mem(r);
}

static GenValue gen_call(u32 n) {
	if (!(node_cfl[n] & C_BUILTIN) || (node_ref[n] != BI_LEN && node_ref[n] != BI_STR_AS_BYTES))
		range_store_barrier(NONE);
	if (node_cfl[n] & C_BUILTIN) return gen_builtin(n, (int)node_ref[n]);
	if (node_cfl[n] & C_FNCALL) return gen_fnptr_call(n);
	if (node_cfl[n] & C_BLOCKCALL) return gen_block_run(n);
	if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE) return gen_construct(n);   /* a literal; with a ref it calls the constructor */
	if (node_cfl[n] & C_INLINE) return gen_inline(n, NONE);
	u32 d = node_ref[n];
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[n];
	tyg_arg args[64]; int na = 0;
	u32 an[64], order[64]; u8 isdef[64]; GenValue vals[64];
	u32 np = s->np > 64 ? 64 : s->np;
	for (u32 i = 0; i < np; i++) { an[i] = extra.v[rec + i]; isdef[i] = an[i] == sparams.v[s->pstart + i].def; }
	if (np) source_order(an, np, isdef, order);
	u32 last_mutation = np ? np - 1 : 0;
	while (last_mutation && !expr_may_mutate(an[order[last_mutation]])) last_mutation--;
	for (u32 k = 0; k < np; k++) {
		u32 i = order[k];
		TypeId pt = sparams.v[s->pstart + i].type;
		u32 save = here_tok;
		if (isdef[i]) here_tok = NT(n);
		if (ptr_param(an[i], pt)) vals[i] = gv_val(gen_call_ptr_arg(an[i], &sparams.v[s->pstart + i]));
		else vals[i] = gen_arg(an[i], pt);
		if (k < last_mutation && vals[i].mem && !arg_is_immutable_or_fresh(an[i])) vals[i] = hold(vals[i], pt);
		here_tok = save;
	}
	for (u32 i = 0; i < np; i++) {
		TypeId pt = sparams.v[s->pstart + i].type;
		if (TK(pt) == TY_PTR) { memset(&args[na], 0, sizeof args[na]); args[na++].val = vals[i].val; }
		else push_arg(args, &na, vals[i], pt);
	}
	if (gen_shadow) trace_line(NT(n));
	TypeId rt = s->ret;
	tyg_sig *sg = sig_of(decls.v[d].aux);
	if (is_scalar(rt)) return gv_val(tyg_call(proc, sg, tyg_direct(decl_sym(d)), args, na, NULL, NULL));
	if (rt == TYPE_NOTHING || rt == TYPE_NEVER) {
		tyg_call(proc, sg, tyg_direct(decl_sym(d)), args, na, NULL, NULL);
		if (rt == TYPE_NEVER) tyg_unreachable(proc);
		return gv_val(0);
	}
	tyg_addr r = temp(rt);
	tyg_call(proc, sg, tyg_direct(decl_sym(d)), args, na, NULL, &r);
	return gv_mem(r);
}

/* ---- inline functions and their #block arguments ---- */

/* inline expansion: the callee's body in place, its parameters bound to the arguments */
static GenValue gen_inline(u32 call, u32 for_node) {
	forget_range_facts();
	u32 d = node_ref[call];
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[call];
	u32 np = s->np > 64 ? 64 : s->np;
	/* evaluate the arguments in the caller's bindings first */
	Store vals[64]; int isblock[64];
	u32 an[64], order[64]; u8 isdef[64];
	for (u32 i = 0; i < np; i++) {
		isblock[i] = TK(sparams.v[s->pstart + i].type) == TY_BLOCK || TK(sparams.v[s->pstart + i].type) == TY_TEXT;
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
		GenValue v = ptr_param(a, pt) ? gv_val(gen_ptr_arg(a)) : gen_arg(a, pt);
		if (can_bind_scalar(sparams.v[s->pstart + i].decl)) vals[i] = (Store){ST_SCALAR, v.val};
		else {
			tyg_addr slot = temp(pt);
			store(slot, v, pt);
			vals[i] = (Store){ST_LOCAL, slot.base};
		}
		here_tok = save;
	}
	u32 lo = s->local_first, hi = s->local_end;
	Store *saved = xrealloc(NULL, (hi - lo + 1) * sizeof(Store));
	memcpy(saved, dstore + lo, (hi - lo) * sizeof(Store));
	tyg_block exit = tyg_block_new(proc);
	for (u32 i = 0; i < np; i++) {
		u32 pd = sparams.v[s->pstart + i].decl;
		if (!isblock[i]) { dstore[pd] = vals[i]; continue; }
		u32 a0 = (for_node != NONE && i == np - 1) ? NONE : extra.v[rec + i];
		/* a block passed on */
		if (a0 != NONE && NK(a0) == N_IDENT && (TK(node_type[a0]) == TY_BLOCK || TK(node_type[a0]) == TY_TEXT)) {
			dstore[pd] = dstore[node_ref[a0]];
			continue;
		}
		BlockBind b;
		b.frame = cur_frame; b.bt = sparams.v[s->pstart + i].type; b.exit = exit;
		if (TK(b.bt) == TY_TEXT) {
			b.body = a0; b.np = 0; b.drec = NONE;
			vpush(binds, b); dstore[pd].kind = ST_BIND; dstore[pd].base = binds.n - 1; continue;
		}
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
		dstore[pd].kind = ST_BIND; dstore[pd].base = binds.n - 1;
	}
	if (inline_depth == 0 && toks.v[decls.v[d].tok].mod != trace_mod) anchor_call(NT(call));
	TypeId rt = s->ret;
	Frame f; memset(&f, 0, sizeof f);
	f.is_inline = 1; f.exit = exit; f.ret = rt;
	if (rt != TYPE_NOTHING && rt != TYPE_NEVER) { f.has_result = 1; f.result = temp(rt); }
	vpush(frames, f);
	u32 old = cur_frame; cur_frame = frames.n - 1;
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	inline_depth++;
	gen_block(body);
	inline_depth--;
	Frame fr = frames.v[cur_frame];
	if (!terminated()) {
		if (fr.has_result && type_void_result(rt)) tyg_zero(proc, fr.result, tsize(rt));   /* ok (tag 0) */
		tyg_jump(proc, fr.exit);
	}
	tyg_block_set(proc, fr.exit);
	cur_frame = old; frames.n--;
	memcpy(dstore + lo, saved, (hi - lo) * sizeof(Store));
	free(saved);
	if (fr.has_result) return load(fr.result, rt);
	if (rt == TYPE_NEVER) tyg_unreachable(proc);   /* the body never reaches fr.exit; keep the block terminated */
	return gv_val(0);
}

static GenValue run_block(BlockBind b, Store *vals, u32 cnt);
static GenValue gen_block_run(u32 call) {
	u32 pd = node_ref[call];
	BlockBind b = binds.v[dstore[pd].base];
	u32 rec = node_aux[call];
	Type *bt = &types.v[b.bt];
	u32 cnt = bt->count;
	Store vals[16];
	for (u32 i = 0; i < cnt && i < 16; i++) {
		TypeId pt = tfields.v[types.v[b.bt].fields + i].type;
		u32 a = extra.v[rec + i];
		tyg_local l = tyg_local_new(proc, tsize(pt) ? tsize(pt) : 1, talign(pt));
		if (ptr_param(a, pt)) tyg_store(proc, tyg_at_local(l, 0), gen_ptr_arg(a));
		else store(tyg_at_local(l, 0), gen_arg(a, pt), pt);
		vals[i].kind = ST_LOCAL; vals[i].base = l;
	}
	return run_block(b, vals, cnt);
}

/* one run of a block, its parameters already in locals */
static GenValue run_block(BlockBind b, Store *vals, u32 cnt) {
	forget_range_facts();
	for (u32 i = 0; i < cnt && i < b.np; i++) { u32 bd = extra.v[b.drec + i]; if (bd != NONE) dstore[bd] = vals[i]; }
	GLoop g; memset(&g, 0, sizeof g);
	g.kind = GL_BLOCKRUN; g.label = NONE; g.frame = b.frame; g.cont = tyg_block_new(proc); g.brk = b.exit;
	vpush(gloops, g);
	u32 old = cur_frame; cur_frame = b.frame;
	TypeId rt = types.v[b.bt].b;
	GenValue res = gv_val(0);
	tyg_addr ra; int has = rt != TYPE_NOTHING && rt != NONE;
	if (has) ra = temp(rt);
	if (has) { GenValue v = gen_block_value(b.body); if (!terminated()) store(ra, v, rt); }
	else gen_block(b.body);
	tyg_block cont = gloops.v[gloops.n - 1].cont;
	if (!terminated()) tyg_jump(proc, cont);
	tyg_block_set(proc, cont);
	cur_frame = old; gloops.n--;
	if (has) res = load(ra, rt);
	return res;
}

/* ---- branches ---- */
static int is_stmt_node(u32 n) {
	switch (NK(n)) {
	case N_RETURN: case N_BREAK: case N_CONTINUE: case N_SET: case N_LET: case N_LOOP: case N_WHILE: case N_FOR:
		return 1;
	}
	return 0;
}
/* an if as or an if let is a statement only where no value is wanted: as an arm of a value it stores its own */
static int is_if_stmt(u32 n, int wants_value) { return !wants_value && (NK(n) == N_IFAS || NK(n) == N_IFLET); }

static void gen_branch(u32 b, tyg_addr *res, TypeId rt) {
	if (NK(b) == N_BLOCK) {
		if (res) { GenValue v = gen_block_value(b); if (!terminated()) store(*res, v, rt); }
		else gen_block(b);
		return;
	}
	if (is_stmt_node(b) || is_if_stmt(b, res != NULL)) { gen_stmt(b); return; }
	if (NK(b) == N_IF && !res) { gen_if(b, 0); return; }
	if (NK(b) == N_MATCH && !res) { gen_match(b, 0); return; }
	GenValue v = gen_value(b);
	if (res && !terminated()) store(*res, v, rt);
}

static int has_value_type(TypeId t) { return t != TYPE_NOTHING && t != TYPE_NEVER && t != TYPE_BAD && t != NONE; }

/* the join after the arms of a branch: no arm fell through to it (every one returned, broke or panicked),
   so it ends like a Never call does, and a caller sees the block terminated instead of reading a value no arm wrote */
static GenValue join_arms(tyg_block jb, int live, int val, tyg_addr res, TypeId rt) {
	tyg_block_set(proc, jb);
	if (live) return val ? load(res, rt) : gv_val(0);
	tyg_unreachable(proc);
	return val ? dummy(rt) : gv_val(0);
}

/* Keep the enclosing facts at a fork and intersect the facts on live edges
   into its join. All copies use stack offsets so nested branches can reallocate. */
static __thread VEC(RangeFact) branch_facts;
typedef struct { u32 base, count; } RangeArms;

static RangeArms range_fork(void) {
	RangeArms a = {branch_facts.n, rfacts.n};
	for (int copy = 0; copy < 2; copy++)
		for (u32 i = 0; i < a.count; i++) vpush(branch_facts, rfacts.v[i]);
	return a;
}

static void range_arm_end(RangeArms a, int live) {
	rfacts.n = a.count;   /* discard facts introduced by this arm */
	for (u32 i = 0; i < a.count; i++) {
		RangeFact *join = &branch_facts.v[a.base + a.count + i];
		if (live) {
			if (rfacts.v[i].key.kind == PK_NONE) join->key.kind = PK_NONE;
			join->flags &= rfacts.v[i].flags;
		}
		rfacts.v[i] = branch_facts.v[a.base + i];
	}
}

static void range_join(RangeArms a) {
	if (a.count) memcpy(rfacts.v, branch_facts.v + a.base + a.count, a.count * sizeof *rfacts.v);
	branch_facts.n = a.base;
}

/* the ifs of the else-if chains being generated: each one's join, and where its value goes */
typedef struct { u32 n; tyg_block jb; int live, val; tyg_addr res; TypeId rt; RangeArms ranges; } IfFrame;
static __thread VEC(IfFrame) if_frames;

static void gen_cond(u32 n, tyg_block tb, tyg_block fb) {
	if (!(NF(n) & F_DUMP) && !(node_cfl[n] & (C_CAPTURE | C_FOLD | C_CONV))) {
		if (NK(n) == N_BIN && !(node_cfl[n] & C_OPTCMP) && (NX(n) == T_AND || NX(n) == T_OR)) {
			tyg_block mid = tyg_block_new(proc);
			if (NX(n) == T_AND) gen_cond(NA(n), mid, fb);
			else gen_cond(NA(n), tb, mid);
			tyg_block_set(proc, mid);
			gen_cond(NB(n), tb, fb);
			return;
		}
		if (NK(n) == N_UN && NX(n) == T_NOT) {
			gen_cond(NA(n), fb, tb);
			return;
		}
	}
	tyg_val c = gen_value(n).val;
	if (!terminated()) tyg_branch(proc, c, tb, fb);
}

static GenValue gen_if(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res = {0}; if (val) res = temp(rt);
	u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	if (node_cfl[n] & (C_IF_THEN | C_IF_ELSE)) {   /* a build constant: only the live arm, the condition has no effects */
		u32 arm = (node_cfl[n] & C_IF_THEN) ? then : els;
		tyg_block jb = tyg_block_new(proc);
		if (arm != NONE) gen_branch(arm, val ? &res : NULL, rt);
		int live = !terminated();
		if (live) tyg_jump(proc, jb);
		return join_arms(jb, live, val, res, rt);
	}
	/* an else-if chain is a loop here, not a call per link: a value match is one chain, as long as its cases */
	u32 base = if_frames.n;
	for (;;) {
		tyg_block tb = tyg_block_new(proc), eb = tyg_block_new(proc), jb = tyg_block_new(proc);
		gen_cond(NA(n), tb, eb);
		RangeArms ranges = range_fork();
		push_cond_facts(NA(n));
		tyg_block_set(proc, tb);
		gen_branch(then, val ? &res : NULL, rt);
		int live = !terminated();
		if (live) tyg_jump(proc, jb);
		tyg_block_set(proc, eb);
		range_arm_end(ranges, live);
		IfFrame f = {n, jb, live, val, res, rt, ranges};
		vpush(if_frames, f);
		/* the else is the next link unless gen_branch would do more with it than call gen_if */
		if (els == NONE || NK(els) != N_IF || (node_cfl[els] & (C_IF_THEN | C_IF_ELSE))) break;
		if (val && ((NF(els) & F_DUMP) || (node_cfl[els] & (C_FOLD | C_CAPTURE)))) break;
		n = els; rt = node_type[n];
		val = val && has_value_type(rt);
		if (val) res = temp(rt);
		then = extra.v[NB(n)]; els = extra.v[NB(n) + 1];
	}
	if (els != NONE) gen_branch(els, val ? &res : NULL, rt);
	GenValue g;
	for (u32 i = if_frames.n;;) {
		IfFrame f = if_frames.v[--i];
		range_arm_end(f.ranges, !terminated());
		range_join(f.ranges);
		if (!terminated()) { tyg_jump(proc, f.jb); f.live = 1; }
		g = join_arms(f.jb, f.live, f.val, f.res, f.rt);
		if (i == base) break;
		IfFrame up = if_frames.v[i - 1];
		if (!up.val) continue;
		/* the link's value goes into the if above it, as gen_value and gen_branch hand on any else */
		if (g.mem && !g.dead && type_opt_niche(node_type[f.n])) g = gv_val(tyg_load(proc, TYG_PTR, g.addr));
		if ((node_cfl[f.n] & C_CONV) && conv_of(f.n) != node_type[f.n]) g = convert(g, node_type[f.n], conv_of(f.n), NT(f.n));
		if (!terminated()) store(up.res, g, up.rt);
	}
	if_frames.n = base;
	return g;
}

static tyg_addr scrut_addr(u32 scrut, TypeId *u) {
	TypeId t = node_type[scrut];
	if (TK(t) == TY_PTR) { *u = types.v[t].a; return tyg_at_val(gen_value(scrut).val, 0); }
	*u = t;
	if (gen_is_place(scrut)) return gen_place(scrut);
	return to_mem(gen_value(scrut), t);
}

static void bind_copy(u32 d, tyg_addr src, TypeId t) {
	tyg_addr l = temp(t);
	if (tsize(t)) tyg_copy(proc, l, src, tsize(t));
	dstore[d].kind = ST_LOCAL; dstore[d].base = l.base;
}

static GenValue gen_match(u32 n, int as_value) {
	if (AS_LET(n) != NONE) gen_stmt(AS_LET(n));   /* if let k = x as V: k first */
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res; if (val) res = temp(rt);
	TypeId u;
	tyg_addr ua = scrut_addr(NA(n), &u);
	/* keep the address in a local: arms may re-evaluate places, but the own binding copies from here */
	tyg_local ul = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(ul, 0), tyg_addr_of(proc, ua));
	tyg_val tag = tag_load(ua, u);
	u32 rec = NB(n);
	u32 narms = extra.v[rec + 1];
	i64 vals_small[256], *vals = vals_small; tyg_block tg_small[256], *tg = tg_small; u32 nv = 0;
	tyg_block def = tyg_block_new(proc), join = tyg_block_new(proc);
	tyg_block arm_small[256], *arm_blocks = arm_small;
	if (narms > 256) {   /* an arm per variant, whatever the enum's size */
		vals = xrealloc(NULL, narms * sizeof *vals);
		tg = xrealloc(NULL, 2 * (size_t)narms * sizeof *tg); arm_blocks = tg + narms;
	}
	int else_arm = -1, live = 0;
	for (u32 i = 0; i < narms; i++) {
		u32 arm = extra.v[rec + 2 + i];
		arm_blocks[i] = NF(arm) & F_ARMJOIN ? def : tyg_block_new(proc);   /* a join gets its target's below */
		if (NX(arm)) { else_arm = (int)i; continue; }
		vals[nv] = node_aux[arm]; tg[nv] = arm_blocks[i]; nv++;
	}
	/* A of A, B => ... jumps to B's block: B is the next arm without F_ARMJOIN */
	for (u32 i = narms, j = nv, next = 0; i-- > 0;) {
		u32 arm = extra.v[rec + 2 + i];
		if (NX(arm)) continue;
		j--;
		if (NF(arm) & F_ARMJOIN) tg[j] = arm_blocks[next]; else next = i;
	}
	if (else_arm >= 0) def = arm_blocks[else_arm];
	if (nv) tyg_branch_table(proc, tyg_convert(proc, TYG_SEXT, TYG_I64, tag), (int)nv, vals, tg, def);
	else tyg_jump(proc, def);
	RangeArms ranges = range_fork();
	for (u32 i = 0; i < narms; i++) {
		u32 arm = extra.v[rec + 2 + i];
		if (NF(arm) & F_ARMJOIN) continue;
		tyg_block_set(proc, arm_blocks[i]);
		if (!NX(arm) && (NF(n) & F_OWN) && node_ref[arm] != NONE) {
			tyg_val base = tyg_load(proc, TYG_PTR, tyg_at_local(ul, 0));
			int whole = (NF(arm) & F_ARMSHARED) != 0;   /* several variants bind the whole value */
			bind_copy(node_ref[arm], tyg_at_val(base, whole ? 0 : types.v[u].payload_off), node_type[arm]);
		}
		gen_branch(NA(arm), val ? &res : NULL, rt);
		range_arm_end(ranges, !terminated());
		if (!terminated()) { tyg_jump(proc, join); live = 1; }
	}
	if (else_arm < 0) { tyg_block_set(proc, def); tyg_unreachable(proc); }
	if (vals != vals_small) { free(vals); free(tg); }
	range_join(ranges);
	return join_arms(join, live, val, res, rt);
}

static GenValue gen_ifas(u32 n, int as_value) {
	if (AS_LET(n) != NONE) gen_stmt(AS_LET(n));   /* if let k = x as V: k first */
	TypeId rt = node_type[n];
	int val = as_value && has_value_type(rt);
	tyg_addr res; if (val) res = temp(rt);
	TypeId u;
	tyg_addr ua = scrut_addr(NA(n), &u);
	tyg_local ul = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(ul, 0), tyg_addr_of(proc, ua));
	tyg_val tag = tag_load(ua, u);
	u32 rec = NB(n);
	u32 then = extra.v[rec + 1], els = extra.v[rec + 2];
	tyg_block tb = tyg_block_new(proc), eb = tyg_block_new(proc), jb = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, node_aux[n])), tb, eb);
	tyg_block_set(proc, tb);
	if (node_ref[n] != NONE) {
		tyg_val base = tyg_load(proc, TYG_PTR, tyg_at_local(ul, 0));
		bind_copy(node_ref[n], tyg_at_val(base, types.v[u].payload_off), decls.v[node_ref[n]].type);
	}
	if (extra.v[rec + 3] != NONE) {   /* the guard: false goes to the else, as if the variant had not matched */
		tyg_block gb = tyg_block_new(proc);
		gen_cond(extra.v[rec + 3], gb, eb);
		tyg_block_set(proc, gb);
	}
	RangeArms ranges = range_fork();
	gen_branch(then, val ? &res : NULL, rt);
	int live = !terminated();
	range_arm_end(ranges, live);
	if (live) tyg_jump(proc, jb);
	tyg_block_set(proc, eb);
	if (els != NONE) {
		if ((NF(n) & F_OWN) && node_aux[els] != NONE && NK(NA(n)) == N_IDENT) {
			tyg_val base = tyg_load(proc, TYG_PTR, tyg_at_local(ul, 0));
			bind_copy(node_aux[els], tyg_at_val(base, 0), u);
		}
		gen_branch(els, val ? &res : NULL, rt);
	}
	range_arm_end(ranges, !terminated());
	range_join(ranges);
	if (!terminated()) { tyg_jump(proc, jb); live = 1; }
	return join_arms(jb, live, val, res, rt);
}

static GenValue gen_iflet(u32 n, int as_value) {
	TypeId rt = node_type[n];
	int isval = as_value && has_value_type(rt);
	tyg_addr res; if (isval) res = temp(rt);
	u32 rec = NA(n);
	u32 val = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2];
	TypeId t = vtype(val);
	int via_ptr = TK(t) == TY_PTR;   /* a pointer to the optional: bind a pointer to its payload */
	tyg_addr a;
	if (via_ptr) { a = tyg_at_val(gen_value(val).val, 0); t = types.v[t].a; }
	else if (gen_is_place(val)) a = gen_place(val);
	else a = to_mem(gen_value(val), t);
	tyg_local al = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(al, 0), tyg_addr_of(proc, a));
	int is_opt = TK(t) == TY_OPT;
	tyg_val tag = tag_load(a, t);
	tyg_block tb = tyg_block_new(proc), eb = tyg_block_new(proc), jb = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, is_opt ? 1 : 0)), tb, eb);
	tyg_block_set(proc, tb);
	TypeId T = types.v[t].a;
	if (via_ptr) {
		tyg_addr pt = temp(decls.v[node_ref[n]].type);
		tyg_store(proc, pt, tyg_addr_of(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), types.v[t].payload_off)));
		dstore[node_ref[n]].kind = ST_LOCAL; dstore[node_ref[n]].base = pt.base;
	} else if (T != TYPE_NOTHING)   /* if let _ = on a Nothing | E binds nothing */
		bind_copy(node_ref[n], tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), types.v[t].payload_off), T);
	if (extra.v[rec + 4] != NONE) {   /* the guard: false goes to the else; no error is bound there (the parser refuses else e) */
		tyg_block gb = tyg_block_new(proc);
		gen_cond(extra.v[rec + 4], gb, eb);
		tyg_block_set(proc, gb);
	}
	RangeArms ranges = range_fork();
	gen_branch(then, isval ? &res : NULL, rt);
	int live = !terminated();
	range_arm_end(ranges, live);
	if (live) tyg_jump(proc, jb);
	tyg_block_set(proc, eb);
	if (node_aux[n] != NONE) bind_copy(node_aux[n], tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), types.v[t].payload_off), types.v[t].b);
	if (els != NONE) gen_branch(els, isval ? &res : NULL, rt);
	range_arm_end(ranges, !terminated());
	range_join(ranges);
	if (!terminated()) { tyg_jump(proc, jb); live = 1; }
	return join_arms(jb, live, isval, res, rt);
}

static GenValue gen_orelse(u32 n) {
	u32 rec = NB(n);
	u32 kind = extra.v[rec], rhs = extra.v[rec + 2];
	TypeId lt = vtype(NA(n));
	TypeId T = node_type[n];
	int via_ptr = TK(lt) == TY_PTR;   /* through a *?T: the result points at the payload */
	tyg_addr a;
	if (via_ptr) { a = tyg_at_val(gen_value(NA(n)).val, 0); lt = types.v[lt].a; }
	else a = to_mem(gen_value(NA(n)), lt);
	tyg_local al = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(al, 0), tyg_addr_of(proc, a));
	int is_opt = TK(lt) == TY_OPT;
	int has = has_value_type(T);   /* Nothing | E orelse ... gives no value */
	tyg_addr res = {0};
	if (has) res = temp(T);
	tyg_val tag = tag_load(a, lt);
	tyg_block okb = tyg_block_new(proc), eb = tyg_block_new(proc), jb = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, is_opt ? 1 : 0)), okb, eb);
	tyg_block_set(proc, okb);
	TypeId inner = types.v[lt].a;
	tyg_addr payload = tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), types.v[lt].payload_off);
	if (has && via_ptr) {
		GenValue p = gv_val(tyg_addr_of(proc, payload));
		if (TK(T) == TY_RESULT) p = convert(p, types.v[T].a, T, NT(n));   /* lifted to a *T | E */
		store(res, p, T);
	} else if (has) {
		if (inner != T) store(res, convert(load(payload, inner), inner, T, NT(n)), T);   /* the checker lifted the orelse to a T | E */
		else if (tsize(T)) tyg_copy(proc, res, payload, tsize(T));
	}
	tyg_jump(proc, jb);
	tyg_block_set(proc, eb);
	if (kind == ORELSE_EXPR) {
		if (is_stmt_node(rhs)) gen_stmt(rhs);
		else { GenValue v = gen_value(rhs); if (!terminated() && has) store(res, v, T); }
	} else {
		if (node_aux[n] != NONE) bind_copy(node_aux[n], tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), types.v[lt].payload_off), types.v[lt].b);
		GenValue v = gen_block_value(rhs);
		if (!terminated() && has) store(res, v, T);
	}
	if (!terminated()) tyg_jump(proc, jb);
	tyg_block_set(proc, jb);
	return has ? load(res, T) : gv_val(0);
}

static GenValue gen_block_value(u32 b) {
	if (NK(b) != N_BLOCK) return gen_value(b);
	u32 cnt = NB(b);
	for (u32 i = 0; i + 1 < cnt; i++) { if (terminated()) break; gen_stmt(extra.v[NA(b) + i]); }
	if (!cnt || terminated()) return dummy(node_type[b] == TYPE_NEVER ? TYPE_INT : node_type[b]);
	u32 last = extra.v[NA(b) + cnt - 1];
	if (NK(last) == N_EXPRSTMT) {
		GenValue g = gen_value(NA(last));
		/* joining the arms put a conversion on the block itself (a variant to its enum, i32 to i64, T to ?T) */
		if ((node_cfl[b] & C_CONV) && conv_of(b) != node_type[b] && !terminated()) g = convert(g, node_type[b], conv_of(b), NT(b));
		return g;
	}
	gen_stmt(last);
	return gv_val(0);
}
