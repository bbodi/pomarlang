/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Calls
 * ====================================================================== */

/* ---- arguments ---- */

/* The nodes belong to this call for the whole recursive check. A nested call can grow extra
   or rewrite its own argument list without invalidating the caller's arguments. */
typedef struct { u32 *v; u32 n; } CallArgs;

/* After an error, check the remaining arguments for their own errors. */
static void check_args_loose(CallArgs actual, u32 from, int skip_blocks) {
	for (u32 i = from; i < actual.n; i++) {
		u32 a = actual.v[i];
		if (NK(a) == N_NAMED) a = NA(a);
		if (NK(a) == N_MARK) a = NA(a);
		if (!skip_blocks || NK(a) != N_BLOCKEXPR) check_expr(a, NONE);
	}
}

/* ---- pointer, slice and #text arguments ---- */
/* the element type a Slice view of a source type has: an Array, a [N]T, a Slice, and bytes for Str and String */
static TypeId slice_elem_of(TypeId src) {
	Type *t = &types.v[src];
	switch (t->kind) {
	case TY_ARRAY: case TY_FIXED: case TY_SLICE: return t->a;
	case TY_STR: case TY_STRING: return TYPE_U8;
	}
	return NONE;
}

/* an Array, [N]T, String or Str (or a pointer to one) where a Slice is wanted (pt: the pointer to it check_ptr_arg
   works with): the argument is marked to be converted (gen makes the slice header). 0 when src is not such a
   source, nothing reported. */
static int slice_conv(u32 a, TypeId src, TypeId pt, const char *fname) {
	TypeId P = types.v[pt].a, et = slice_elem_of(src);
	if (TK(P) != TY_SLICE || TK(src) == TY_SLICE || et == NONE || !slice_elem_matches(et, P)) return 0;
	if (type_is_own(et)) error_at(NT(a), "no slice of own elements: %s is own", type_str(et));
	else if (types.v[pt].b && TK(src) == TY_STR) error_at(NT(a), "%s takes []mut u8, a Str is read-only", fname);
	else conv_set(a, pt);
	return 1;
}

/* a pointer parameter as the messages spell it: *T or *mut T, and []T or []mut T for a slice */
static const char *param_str(TypeId P, int m) {
	static __thread char bufs[4][256]; static __thread int bi;
	char *r = bufs[bi++ & 3];
	if (TK(P) == TY_SLICE) snprintf(r, 256, m ? "[]mut %s" : "[]%s", type_str(types.v[P].a));
	else snprintf(r, 256, m ? "*mut %s" : "*%s", type_str_bare(P));
	return r;
}

/* a read-only view where a writable one is wanted */
static COLD int ro_view_given(u32 a, TypeId t, TypeId P, const char *fname) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	/* a call's result gets the hint that marks the call */
	if (TK(t) != TY_SLICE || types.v[t].b == 1 || TK(P) != TY_SLICE || !is_place(a)) return 0;
	error_at(NT(a), "%s takes []mut %s, and %s is a %s: its elements are read-only; a writable view is mut a.slice(i, j)",
		fname, type_str(types.v[P].a), arg_text(a), type_str(t));
	return 1;
}
static void ptr_coerce(u32 a, TypeId t, TypeId pt, int sl) {
	if (sl && !convertible(t, pt)) {
		const char *want, *got;
		type_str_pair(types.v[pt].a, t, &want, &got);
		if (TK(t) != TY_BAD) error_at(NT(a), "expected %s, found %s", want, got);
		return;
	}
	coerce(a, t, pt, NT(a));
}
static TypeId peek_arg_w(u32 a, int w);
static int tail_is_value(u32 s);
/* an if, match, if let, if as, orelse or block given as a value */
static int is_value_branching(u32 n) {
	switch (NK(n)) {
	case N_IF: case N_MATCH: case N_IFLET: case N_IFAS: case N_ORELSE: case N_BLOCK: return 1;
	case N_BLOCKEXPR: return extra.v[NA(n)] == 0;   /* { ... } run on the spot, not a block with parameters */
	}
	return 0;
}
/* what the values a branching argument yields are, read before it is checked: YIELD_OTHER when one is not a list
   ([a, b] or [N]T[a, b]), YIELD_NONE when every arm leaves (return, continue, a block that ends in a statement) */
enum { YIELD_OTHER, YIELD_NONE, YIELD_LISTS };
static int arms_yield(int x, int y) { return x == YIELD_OTHER || y == YIELD_OTHER ? YIELD_OTHER : x > y ? x : y; }
static int yields_of(u32 n) {
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_ARRAYLIT: case N_FIXEDLIT: return YIELD_LISTS;
	case N_RETURN: case N_BREAK: case N_CONTINUE: return YIELD_NONE;
	case N_BLOCK: {
		u32 last = b ? extra.v[a + b - 1] : NONE;
		if (last == NONE) return YIELD_NONE;
		if (NK(last) == N_EXPRSTMT) return yields_of(NA(last));
		return tail_is_value(last) ? yields_of(last) : YIELD_NONE;
	}
	case N_BLOCKEXPR: return extra.v[a] == 0 ? yields_of(extra.v[a + 1]) : YIELD_OTHER;
	/* x orelse [1, 2]: x is a ?T or a T | E, never a list, so what it holds counts only when the right side is a list
	   too; x orelse return yields what x holds, which is not known before x is checked */
	case N_ORELSE: return yields_of(extra.v[b + 2]) == YIELD_LISTS ? YIELD_LISTS : YIELD_OTHER;
	case N_IF: return b != NONE && extra.v[b + 1] != NONE ? arms_yield(yields_of(extra.v[b]), yields_of(extra.v[b + 1])) : YIELD_OTHER;
	case N_IFAS: return extra.v[b + 2] != NONE ? arms_yield(yields_of(extra.v[b + 1]), yields_of(extra.v[b + 2])) : YIELD_OTHER;
	case N_IFLET: return extra.v[a + 2] != NONE ? arms_yield(yields_of(extra.v[a + 1]), yields_of(extra.v[a + 2])) : YIELD_OTHER;
	case N_MATCH: {
		int r = YIELD_NONE;
		for (u32 i = 0; i < extra.v[b + 1]; i++) r = arms_yield(r, yields_of(NA(extra.v[b + 2 + i])));
		return r;
	}
	}
	return YIELD_OTHER;
}
static int yields_only_lists(u32 n) { return yields_of(n) != YIELD_OTHER; }
/* the type a read-only []T parameter hands an if, match or block given for it, so arms of two lengths meet as a []T.
   A []u8 also takes a Str or a String, which is no []u8 as a value: there only arms that are all lists get it */
static TypeId slice_arg_exp(u32 a, TypeId P) {
	if (!is_value_branching(a) || TK(types.v[P].a) == TY_TPARAM) return NONE;
	if (types.v[P].a == TYPE_U8 && !yields_only_lists(a)) return NONE;
	return P;
}
/* &x, &mut x or mut p given for a ?*T parameter: the argument is checked as for a *T, and the pointer is the ?*T.
   mut x of an optional is no pointer passed on: it lends the ?*mut T itself, as for any mut parameter */
static int opt_ptr_arg(u32 a, TypeId pt) {
	if (!type_opt_niche(pt) || TK(types.v[pt].a) != TY_PTR) return 0;
	if (NK(a) == N_ADDR) return 1;
	if (NK(a) != N_MARK || NX(a) != MARK_MUT) return 0;
	TypeId t = peek_arg_w(NA(a), 1);   /* NONE for [], &[] and a block */
	return t != NONE && TK(t) != TY_OPT && TK(t) != TY_NONE_LIT;
}

static COLD void readonly_ptr_arg(u32 a, TypeId t, TypeId P) {
	/* Only an immutable let that holds a writable pointer can grant access by changing the binding. */
	u32 d = NK(a) == N_IDENT ? node_ref[a] : NONE;
	if (inst_ctx == NONE && d != NONE && decls.v[d].kind == D_LOCAL && TK(decls.v[d].type) == TY_PTR &&
			types.v[decls.v[d].type].b && decls.v[d].tok && toks.v[decls.v[d].tok - 1].kind == T_LET)
		error_at(NT(a), "%s is read-only; declare it let mut to write through it", str_of(decls.v[d].name));
	else error_at(NT(a), "%s is read-only; this argument requires %s", type_str(t), param_str(P, 1));
}

static COLD void temporary_mut_arg(u32 a, TypeId P, const char *fname) {
	TypeId t = node_type[a];
	if (t == NONE || TK(t) == TY_BAD) return;
	if (TK(P) == TY_SLICE && t == TYPE_STR)
		error_at(NT(a), "%s takes %s, a Str is read-only", fname, param_str(P, 1));
	else if (TK(P) == TY_SLICE && TK(t) == TY_SLICE && !types.v[t].b)
		error_at(NT(a), "%s takes %s, this temporary view has read-only elements", fname, param_str(P, 1));
	else if (TK(P) == TY_SLICE && slice_elem_of(t) != types.v[P].a)
		error_at(NT(a), "%s takes %s, found %s", fname, param_str(P, 1), type_str(t));
	else if (TK(P) == TY_SLICE && NK(a) == N_ARRAYLIT && NB(a))
		error_at(NT(a), "%s takes %s: bind the temporary as let mut items: [%u]%s = %s, then pass &mut items",
			fname, param_str(P, 1), NB(a), type_str(types.v[P].a), arg_text(a));
	else error_at(NT(a), "%s takes %s: bind the temporary with let mut before passing it", fname, param_str(P, 1));
}
static void check_ptr_arg(u32 a, TypeId pt, const char *fname, int sl) {
	TypeId P = types.v[pt].a; int m = types.v[pt].b != 0;
	if (NK(a) == N_MARK && NX(a) == MARK_OWN) { error_at(NT(a), "%s only borrows this argument, drop the own", fname); }
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) {
		if (NF(a) & F_RECVMUT) write_ctx = 1;   /* mut g[i].f(): a user type's g[i] is op::index_mut */
		TypeId t = check_expr(NA(a), NONE);
		set_type(a, t);
		if (TK(t) != TY_PTR) {
			if (NF(a) & F_RECVMUT) {
				if (!m) { mut_unneeded(a, fname); return; }
				if (NK(NA(a)) == N_DOTCALL) {
					error_at(NT(a), "%s writes what %s gives, a temporary: mark that call, write (mut %s).%s(...)",
						fname, str_of(TOKSTR(NT(NA(a)))), arg_text(NA(a)), fname);
					return;
				}
				if (ro_view_given(NA(a), t, P, fname)) return;
				recv_mut_addr(a); check_ptr_arg(a, pt, fname, sl); return;
			}
			/* mut xs of a writable view handed on: &mut xs */
			if (m && t == P && TK(t) == TY_SLICE && types.v[t].b == 1 && is_place(NA(a))) {
				recv_mut_addr(a); nodes.v[a].flags &= ~F_RECVMUT; check_ptr_arg(a, pt, fname, sl); return;
			}
			if (m && ro_view_given(NA(a), t, P, fname)) return;
			if (m && !is_place(NA(a))) { temporary_mut_arg(NA(a), P, fname); return; }
			const char *nm = NK(NA(a)) == N_IDENT ? str_of(NA(NA(a))) : "x";
			if (TK(t) != TY_BAD) error_at(NT(a), "%s is not a pointer, write &mut %s", nm, nm);
			return;
		}
		if (!m) { mut_unneeded(a, fname); return; }
		if (!types.v[t].b) { readonly_ptr_arg(NA(a), t, P); return; }
		if (loops.n) check_source_change(NA(a), sl ? CHANGE_ELEMENTS : CHANGE_RELEND, NT(a));
		if (slice_conv(a, types.v[t].a, pt, fname)) return;
		ptr_coerce(a, t, pt, sl);
		return;
	}
	if (NK(a) == N_ADDR && (NF(a) & F_MUT) && m && TK(P) == TY_SLICE && types.v[P].b == 1) {
		/* &mut s for a []mut T: the view's own elements must be writable */
		/* a write: a user index inside is rewritten to its writing form by this first look */
		TypeId arg_type = peek_arg_w(NA(a), 1);
		if (arg_type != NONE && TK(arg_type) == TY_SLICE && types.v[arg_type].b != 1) {
			error_at(NT(a), "%s takes []mut %s, and %s is a %s: its elements are read-only; a writable view is mut a.slice(i, j)",
				fname, type_str(types.v[P].a), arg_text(NA(a)), type_str(arg_type));
			check_expr(NA(a), NONE); set_type(a, TYPE_BAD); return;
		}
	}
	if (NK(a) == N_ADDR && (NF(a) & F_MUT) && !m) {   /* the place without the &mut, which would fail again on a let */
		if (TK(P) == TY_SLICE) error_at(NT(a), "%s takes %s, not []mut: write %s", fname, param_str(P, 0), arg_text(a));
		else error_at(NT(a), "%s takes %s, not *mut: write &%s", fname, param_str(P, 0), arg_text(a));
		check_expr(NA(a), NONE); set_type(a, TYPE_BAD);
		return;
	}
	if (NK(a) == N_ADDR && !m && TK(P) == TY_SLICE && toks.v[NT(a)].kind == T_AMP) {
		/* a []T takes the array, the list or the view as it is */
		const char *list = bare_list_text(NA(a));
		if (list) error_at(NT(a), "%s takes %s, drop the & and the %s: write %s", fname, param_str(P, 0), type_str(check_expr(NA(a), NONE)), list);
		else {
			error_at(NT(a), "%s takes %s, drop the &: write %s", fname, param_str(P, 0), arg_text(a));
			check_expr(NA(a), NK(NA(a)) == N_ARRAYLIT ? P : NONE);
		}
		set_type(a, TYPE_BAD);
		return;
	}
	u32 lends = lends_elements;
	if (sl && m) lends_elements = a;
	TypeId t = check_expr(a, NK(a) == N_ARRAYLIT ? pt : !m && TK(P) == TY_SLICE ? slice_arg_exp(a, P) : NONE);
	lends_elements = lends;
	if (sl && m && loops.n && NK(a) == N_ADDR && !(node_cfl[a] & C_USERIDX)) check_source_change(NA(a), CHANGE_ELEMENTS, NT(a));
	if (!m && TK(P) == TY_SLICE) lint_fixed_list(a, P);
	/* A slice and its read-only view have the same header. A pointer that can replace the
	   source header must keep the original element type. */
	if (TK(P) == TY_SLICE && !types.v[P].b) {
		int ptr = TK(t) == TY_PTR;
		TypeId src = ptr ? types.v[t].a : t;
		if (TK(src) == TY_SLICE && src != P && (m ? types.v[src].a == types.v[P].a : slice_elem_matches(types.v[src].a, P)))
			t = ptr ? type_ptr(P, types.v[t].b) : P;
	}
	if (NK(a) == N_ADDR) {
		if (m && !(NF(a) & F_MUT)) {
			if (!is_place(NA(a))) { temporary_mut_arg(NA(a), P, fname); return; }
			if (toks.v[NT(a)].kind == T_AMP) diag_fix_stage(toks.v[NT(a)].off + 1, 0, "mut ");
			error_code_at(NT(a), DCODE_MARK_MISSING, NONE, "%s takes %s, write &mut %s", fname, param_str(P, 1), arg_text(a));
			return;
		}
		if (TK(t) == TY_PTR && slice_conv(a, types.v[t].a, pt, fname)) return;
		ptr_coerce(a, t, pt, sl);
		return;
	}
	if (m && ro_view_given(a, t, P, fname)) return;
	if (TK(t) == TY_PTR) {
		if (m) {
			if (types.v[t].b && chain_marked(a)) ptr_coerce(a, t, pt, sl);   /* bump(mut ps.first_mut()): the mut covers the *mut the chain gives */
			else if (types.v[t].b) mark_missing(a, fname, param_str(P, 1), "mut", a == dot_recv);
			else if (node_cfl[a] & C_RO) readonly_ptr_arg(a, t, P);
			else ptr_coerce(a, t, pt, sl);
			return;
		}
		if (slice_conv(a, types.v[t].a, pt, fname)) return;
		ptr_coerce(a, t, pt, sl);
		return;
	}
	if (m) {
		/* (mut xs.slice(0, 2)).fill(0): a writable view is a pointer and a length, its temporary is passed like a place */
		if (t == P && TK(t) == TY_SLICE && chain_marked(a) && types.v[t].b == 1) { node_cfl[a] |= C_ADDR | C_TEMP; return; }
		if (TK(t) != TY_BAD && chain_marked(a))
			error_at(NT(a), "%s writes what this call gives, a temporary: bind it, let mut v = ..., then mut v.%s(...)", fname, fname);
		else if (TK(t) == TY_BAD) { }
		else if (t != P && P == allocator_type()) {
			allocator_missing = 1;
			error_at(NT(a), "%s needs an allocator first: write %s(mut allocator, %s%s)", fname, fname, arg_text(a), cont_more ? ", ..." : "");
		}
		/* &mut only helps when the place holds what the function writes; a slice takes any array or string */
		else if (t != P && TK(P) != TY_SLICE) error_at(NT(a), "%s takes %s, not %s", fname, param_str(P, 1), type_str(t));
		else if (!is_place(a) && !(a == dot_recv && NK(a) == N_DOTCALL && (node_cfl[a] & C_BUILTIN) && node_ref[a] == BI_SLICE))
			temporary_mut_arg(a, P, fname);
		else mark_missing(a, fname, param_str(P, 1), "&mut", a == dot_recv);
		return;
	}
	if (slice_conv(a, t, pt, fname)) {
		node_cfl[a] |= C_ADDR;
		if (!is_place(a)) node_cfl[a] |= C_TEMP;
		return;
	}
	if (t != P && TK(t) != TY_BAD) {
		/* a String passed where *Str is wanted, or a variant where *Enum is: not a place of the right type */
		if (TK(P) == TY_SLICE)
			error_at(NT(a), "expected %s: an Array, a [N]T or a slice of %s, found %s", type_str(sl ? P : pt), type_str(types.v[P].a), type_str(t));
		else error_at(NT(a), "expected %s or a %s, found %s", type_str(pt), type_str(P), type_str(t));
		return;
	}
	node_cfl[a] |= C_ADDR;
	if (!is_place(a)) {
		node_cfl[a] |= C_TEMP;
		if (type_is_own(t)) error_at(NT(a), "result not consumed");
	}
}

/* an argument for a Slice[T] or Slice[T, mut] parameter: an Array, a [N]T, a Slice, a Str or String for bytes, or a
   pointer to one, with the marks a pointer parameter asks for. gen passes the view by value. */
static struct { TypeId slice, ptr; } slice_ptrs[16];   /* the pointer types asked for last: no type lookup at each call. ptr 0 is a free slot */
static void check_slice_arg(u32 a, TypeId pt, const char *fname) {
	if (types.v[pt].b == 1) {
		u32 value = a;
		if (NK(a) == N_ADDR || (NK(a) == N_MARK && NX(a) == MARK_MUT)) value = NA(a);
		if (NK(value) == N_ARRAYLIT && !NB(value)) {
			check_expr(value, pt);
			if (value == a) node_cfl[a] |= C_ADDR | C_TEMP;   /* pass the empty header like any other slice value */
			else {
				const char *mark = NK(a) == N_MARK ? "mut" : (NF(a) & F_MUT) ? "&mut" : "&";
				error_at(NT(a), "%s takes %s: drop the %s and pass [] directly", fname, param_str(pt, 1), mark);
				set_type(a, TYPE_BAD);
			}
			return;
		}
	}
	u32 k = pt & 15;
	if (!slice_ptrs[k].ptr || slice_ptrs[k].slice != pt) { slice_ptrs[k].slice = pt; slice_ptrs[k].ptr = type_ptr(pt, types.v[pt].b); }
	check_ptr_arg(a, slice_ptrs[k].ptr, fname, 1);
}

static void check_text_arg(u32 a) {
	u32 old = text_node; text_node = a;
	TypeId t = check_expr(a, NONE); text_node = old;
	if (TK(t) != TY_STR && TK(t) != TY_STRING && TK(t) != TY_TEXT && TK(t) != TY_BAD)
		error_at(NT(a), "#text takes a string, Str or String");
}

/* f() without the block it takes; s.chars().len() is counting code points, which chars_count does */
/* a block for the #block type pt as it is written, with the declaration's parameter names: { a, b => ... } */
static COLD const char *block_shape(TypeId pt) {
	static char buf[200];
	size_t len = 0;
	buf_addf(buf, sizeof buf, &len, "{ ");
	for (u32 k = 0; k < types.v[pt].count; k++)
		buf_addf(buf, sizeof buf, &len, "%s%s", k ? ", " : "", str_of(tfields.v[types.v[pt].fields + k].name));
	buf_addf(buf, sizeof buf, &len, "%s... }", types.v[pt].count ? " => " : "");
	return buf;
}
static COLD void missing_block(u32 n, const char *fname, TypeId pt) {
	/* a block that gives a value is no loop body: sort_by's comparator */
	if (types.v[pt].b != TYPE_NOTHING) { error_at(NT(n), "%s takes a block: %s(..., %s)", fname, fname, block_shape(pt)); return; }
	u32 lo = NONE, hi = NONE;
	span_of(n, &lo, &hi);
	if (hi != NONE && hi + 1 < toks.n && toks.v[hi + 1].kind == T_LPAREN) {   /* f() has no token inside its parentheses */
		int depth = 0;
		for (u32 t = hi + 1; t < toks.n && toks.v[t].kind != T_EOF; t++) {
			if (toks.v[t].kind == T_LPAREN) depth++;
			else if (toks.v[t].kind == T_RPAREN && --depth == 0) { hi = t; break; }
		}
	}
	int then_len = hi != NONE && hi + 2 < toks.n && toks.v[hi + 1].kind == T_DOT && !strcmp(str_of(TOKSTR(hi + 2)), "len");
	if (then_len && !strcmp(fname, "chars")) error_at(NT(n), "chars is a loop, not an Array: s.chars_count() counts the code points");
	else if (then_len) error_at(NT(n), "%s is a loop, not an Array: count in for x in %s(...) { }", fname, fname);
	else error_at(NT(n), "%s takes a block: for x in %s(...) { }, or %s(..., { x => ... })", fname, fname, fname);
}

/* &x given where the parameter takes the value: the hint writes x */
static COLD void addr_by_value(u32 a, TypeId pt, const char *who) {
	check_expr(NA(a), NONE);
	const char *x = arg_text(a);
	error_at(NT(a), "%s takes %s by value, write %s", who, type_str(pt), x);
	set_type(a, TYPE_BAD);
}

/* ---- paste sites, and check_args: each argument against its parameter ---- */
/* every place code is pasted, for warn_pastes: a call of an inline function, or a run of a #block parameter
   (callee NONE). owner is the function it is written in; up the call whose block argument it is written in */
typedef struct { u32 owner, callee, up, handed; } Paste;   /* handed: the call passes the owner's own #block on */
static VEC(Paste) pastes;
static u32 paste_up = NONE, for_paste;
static u32 paste_site(u32 callee) {
	Paste p = {fsig ? sigs.v[fsig_id].decl : NONE, callee, paste_up, 0};
	vpush(pastes, p);
	return pastes.n - 1;
}

/* is argument a a block: one written out, { x => ... }, or a #block parameter handed on */
static int is_block_arg(u32 a) {
	if (NK(a) == N_BLOCKEXPR) return 1;
	if (NK(a) != N_IDENT) return 0;
	u32 d = lookup_local(NA(a));
	return d != NONE && TK(decls.v[d].type) == TY_BLOCK;
}

/* A writable copy that contains a writable reference can change storage in the caller.
   A named value lends that access with mut. A freshly built value can go straight in. */
static int check_mut_copy(u32 a, TypeId pt, const char *fname) {
	if (type_is_own(pt) || !type_shares_mut(pt) || NK(a) == N_ADDR) return 0;
	int marked = NK(a) == N_MARK;
	if (marked && NX(a) != MARK_MUT) return 0;   /* the normal ownership diagnostic */
	u32 value = marked ? NA(a) : a;
	int save = write_ctx;
	if (marked) write_ctx = 1;
	TypeId t = check_value(value, pt, MV_BORROW);
	write_ctx = save;
	if (marked) set_type(a, t);
	if (is_place(value)) {
		if ((!writable(value) && !loop_copy_place(value)) || (node_cfl[value] & C_RO))
			error_at(NT(value), "read-only value cannot be passed to a mut parameter: %s holds a writable reference that %s could write through", type_str(pt), fname);
		else if (!marked) {
			char want[256];
			snprintf(want, sizeof want, "mut %s", type_str(pt));
			mark_missing(value, fname, want, "mut", a == dot_recv);
		} else if (loops.n) check_source_change(value, CHANGE_LEND, NT(a));
	} else if (ro_shared_source(value, NT(value))) {
		error_at(NT(value), "read-only value cannot be passed to a mut parameter: %s holds a writable reference that %s could write through", type_str(pt), fname);
	} else if (!marked && wrapped_mut_place(value, NT(value))) {
		char want[256];
		snprintf(want, sizeof want, "mut %s", type_str(pt));
		mark_missing(value, fname, want, "mut", a == dot_recv);
	}
	return 1;
}

/* the receiver a, a pointer, given for a plain T: *a when the pointee is a T, else a as it is */
static NOINLINE u32 recv_through_ptr(u32 n, u32 a, TypeId pt) {
	TypeId rt = node_type[a];
	if (NK(n) != N_DOTCALL || NA(n) != a || TK(pt) == TY_BAD || type_is_own(pt) || type_is_nocopy(pt)) return a;
	if (convertible(rt, pt) || !convertible(types.v[rt].a, pt)) return a;
	u32 d = mk_node(N_DEREF, 0, 0, NT(a), a, 0);   /* mk_node may move nodes.v */
	nodes.v[n].a = d;
	return d;
}

/* sig is read once, here: it may be in sigs, which checking an argument can move */
typedef struct { u32 rec; int missing_block; } CheckedArgs;
static CheckedArgs check_args(CallArgs actual, u32 n, const Sig *sig, const char *fname, int block_from_for, u32 site) {
	Sig s = *sig;
	CheckedArgs result = {0};
	u32 res[64]; u32 np = s.np > 64 ? 64 : s.np;
	for (u32 i = 0; i < np; i++) res[i] = NONE;
	u32 pos = 0;
	int named_seen = 0, bad_name = 0;
	for (u32 i = 0; i < actual.n; i++) {
		u32 a = actual.v[i];
		if (NK(a) == N_NAMED) {
			named_seen = 1;
			StrId nm = TOKSTR(NT(a));
			u32 j;
			for (j = 0; j < np; j++) if (sparams.v[s.pstart + j].name == nm && nm != S_blank) break;
			if (j == np) {
				int fi = -1;
				if (ctor_fields_of != NONE) tfield_type(ctor_fields_of, nm, NULL, &fi);
				if (fi >= 0)
					error_at(NT(a), "%s has no parameter %s: %s(...) calls fn %s; %s.with_fields(%s = ...) sets the fields",
						fname, str_of(nm), fname, fname, fname, str_of(nm));
				else error_at(NT(a), "%s has no parameter %s%s", fname, str_of(nm), near_param(s.pstart, s.np, nm));
				bad_name = 1; continue;
			}
			if (res[j] != NONE) { error_at(NT(a), "%s passed twice", str_of(nm)); continue; }
			res[j] = NA(a);
			continue;
		}
		/* a block goes to the #block parameter, the last one, wherever it stands: f(gap = 2, { ... }) */
		if (np && TK(sparams.v[s.pstart + np - 1].type) == TY_BLOCK && is_block_arg(a)) {
			if (res[np - 1] != NONE) error_at(NT(a), "%s takes one block", fname);
			else res[np - 1] = a;
			continue;
		}
		if (named_seen) { error_at(NT(a), "positional arguments come before named ones"); continue; }
		if (pos >= np) { error_at(NT(a), "too many arguments to %s", fname); break; }
		if (sparams.v[s.pstart + pos].def != NONE) {
			error_at(NT(a), "%s has a default, pass it by name", str_of(sparams.v[s.pstart + pos].name)); pos++; continue;
		}
		res[pos++] = a;
	}
	allocator_missing = 0;
	int lists_save = lint_lists_off;
	lint_lists_off = (decls.v[s.decl].flags & DF_INSTANCE) != 0;
	for (u32 j = 0; j < np; j++) {
		SigParam *sp = &sparams.v[s.pstart + j];
		TypeId pt = sp->type;
		if (TK(pt) == TY_BLOCK && j == np - 1 && block_from_for) { res[j] = for_block_body; continue; }
		if (res[j] == NONE) {
			if (sp->def != NONE) { res[j] = sp->def; continue; }
			if (bad_name) {}   /* a misnamed one is the one missing */
			else if (TK(pt) == TY_BLOCK && j == np - 1) { missing_block(n, fname, pt); result.missing_block = 1; }
			else if (!allocator_missing) error_at(NT(n), "missing argument %s to %s", str_of(sp->name), fname);   /* the arguments were one off */
			continue;
		}
		u32 a = res[j];
		if (TK(pt) == TY_TEXT && NK(a) == N_BLOCKEXPR) { error_at(NT(a), "%s takes text, not a block: write %s(\"...\")", fname, fname); continue; }
		if (TK(pt) == TY_TEXT) { check_text_arg(a); continue; }
		if (TK(pt) == TY_BLOCK) {
			/* a #block parameter passed on to another inline function */
			if (NK(a) == N_IDENT) {
				u32 bd = lookup_local(NA(a));
				if (bd != NONE && TK(decls.v[bd].type) == TY_BLOCK) {
					TypeId have = decls.v[bd].type;
					int same = types.v[have].count == types.v[pt].count && types.v[have].b == types.v[pt].b;
					for (u32 k = 0; same && k < types.v[pt].count; k++) {
						TField x = tfields.v[types.v[have].fields + k], y = tfields.v[types.v[pt].fields + k];
						same = x.type == y.type && x.offset == y.offset;
					}
					if (!same) error_at(NT(a), "%s is a #block of a different shape than %s takes", str_of(NA(a)), fname);
					node_ref[a] = bd;
					decls.v[bd].flags |= DF_READ;
					set_type(a, pt);
					if (site != NONE) pastes.v[site].handed = 1; else paste_site(NONE);
					continue;
				}
			}
			if (NK(a) != N_BLOCKEXPR) { error_at(NT(a), "%s takes a block here: %s", fname, block_shape(pt)); check_expr(a, NONE); continue; }
			u32 rec = NA(a);
			u32 bnp = extra.v[rec];
			if (bnp != types.v[pt].count) error_at(NT(a), "the block takes %u parameters, not %u", types.v[pt].count, bnp);
			int own_block = 0;
			for (u32 k = 0; k < types.v[pt].count; k++)
				if (tfields.v[types.v[pt].fields + k].offset && type_is_own(tfields.v[types.v[pt].fields + k].type)) own_block = 1;
			/* break leaves the call: not one that would be left without its value, nor a builtin's comparator */
			const char *nobreak = NULL;
			if (decls.v[s.decl].flags & DF_BUILTIN) nobreak = "it is a builtin";
			else if (s.ret == TYPE_NEVER) nobreak = "it returns Never";
			else if (s.ret != TYPE_NOTHING) nobreak = "it returns a value";
			u32 drec = extra.n;
			for (u32 k = 0; k < bnp; k++) vpush(extra, NONE);
			u32 up = paste_up;
			if (site != NONE) paste_up = site;
			check_block_body(&extra.v[rec + 1], bnp < types.v[pt].count ? bnp : types.v[pt].count, extra.v[rec + 1 + bnp], pt, 1, own_block,
				decls.v[s.decl].name, nobreak, NT(a), drec);
			paste_up = up;
			node_aux[a] = drec;
			set_type(a, pt);
			continue;
		}
		if (TK(pt) == TY_PTR) { check_ptr_arg(a, pt, fname, 0); continue; }
		if (opt_ptr_arg(a, pt)) { check_ptr_arg(a, types.v[pt].a, fname, 0); continue; }
		if (TK(pt) == TY_SLICE && !(j < np && a == sp->def)) { check_slice_arg(a, pt, fname); continue; }
		if (sp->mut && a != sp->def && check_mut_copy(a, pt, fname)) continue;
		if (NK(a) == N_MARK && NX(a) == MARK_MUT) { error_at(NT(a), "nothing to mutate"); check_expr(NA(a), NONE); continue; }
		if (NK(a) == N_ADDR) { addr_by_value(a, pt, fname); continue; }
		if (j < np && a == sp->def) continue; /* defaults are checked with the signature */
		/* the caller marks an own value it hands over, like &mut; a plain value is copied and takes no mark */
		int marked = NK(a) == N_MARK && NX(a) == MARK_OWN;
		/* a temporary given to the first x: T of a function returning T comes back, so nothing is given up: x.a().b() */
		int returns = j == 0 && pt == s.ret && !is_place(a);
		if (!marked && !returns && type_is_own(pt) && !is_place(a) && !(decls.v[s.decl].flags & DF_BUILTIN))
			error_at(NT(a), "%s takes %s by own, write %s(own %s)", fname, str_of(sp->name), fname, NK(a) == N_IDENT ? str_of(NA(a)) : "...");
		/* in a generic body the mark follows T */
		else if (marked && !type_is_own(pt) && inst_ctx == NONE && TK(pt) != TY_BAD && !(decls.v[s.decl].flags & DF_BUILTIN))
			{ plain_own_said = NT(a); error_at(NT(a), "%s is plain, nothing changes hands: write %s(%s)", type_str(pt), fname, NK(NA(a)) == N_IDENT ? str_of(NA(NA(a))) : "..."); }
		/* p.f() with p a *T and f taking a plain T reads the receiver through the pointer, as p.x and p.len() do.
		   Finding f checked the receiver already: its type is known */
		if (j == 0 && a == dot_recv && node_type[a] != NONE && TK(node_type[a]) == TY_PTR && TK(pt) != TY_PTR)
			res[j] = a = recv_through_ptr(n, a, pt);
		/* no escape check: where the callee puts the value is not visible here, the debug depth check sees the store */
		TypeId t = check_value(a, pt, type_is_own(pt) ? MV_MOVE : MV_BORROW);
		sp = &sparams.v[s.pstart + j];   /* checking it may have grown sparams */
		u32 av = marked ? NA(a) : a;   /* a copy given to mut x is writable: not one that reaches through a read-only *mut */
		if ((type_is_own(pt) || sp->mut) && (node_cfl[av] & C_RO) && (types.v[t].flags & TF_HAS_MUT) && is_place(av))
			error_at(NT(a), "read-only value cannot be passed %s: %s holds a *mut that %s could write through",
				type_is_own(pt) ? "by own" : "to a mut parameter", type_str(t), fname);
	}
	lint_lists_off = lists_save;
	/* the block runs while the other arguments live: a pointer among them may reach a narrowed local */
	if (np && TK(sparams.v[s.pstart + np - 1].type) == TY_BLOCK)
		for (u32 j = 0; j + 1 < np; j++) if (res[j] != NONE) keep_roots(res[j], NT(n));
	result.rec = extra.n;
	for (u32 j = 0; j < np; j++) vpush(extra, res[j]);
	return result;
}

static TypeId check_builtin(CallArgs actual, u32 n, int bi, TypeId exp, u32 decl, TypeId ctor_type);
static TypeId check_constructor(CallArgs actual, u32 n, u32 tyref, TypeId exp, int mark);

static int fn_takes_named_type(u32 d, StrId name);
static TypeId recv_type_peek(u32 r);

/* what function d's first parameter takes, roughly: a type's name, or one of these */
/* T; [T], Array, [N]T; Str, String; a number */
enum { FIRST_NONE = NONE, FIRST_ANY = NONE - 1, FIRST_SEQ = NONE - 2, FIRST_TEXT = NONE - 3, FIRST_NUM = NONE - 4 };
static StrId fn_first_kind(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return FIRST_NONE;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) == N_TY_FIXED) return FIRST_SEQ;
	if (NK(pn) == N_TY_NUM || NK(pn) == N_TY_UINT_BITS) return FIRST_NUM;
	if (NK(pn) != N_TY_NAME) return FIRST_NONE;
	StrId first = extra.v[NB(pn) + 1];
	u32 prec = decl_tparams(d, NULL);
	if (prec != NONE) for (u32 i = 0; i < extra.v[prec]; i++) if (tparam_name(prec, i) == first) return FIRST_ANY;
	if (first == S_Slice || first == S_Array) return FIRST_SEQ;
	if (first == S_Str || first == S_String) return FIRST_TEXT;
	return first;
}
static int first_kind_accepts(StrId k, TypeId t) {
	int tk = TK(t);
	if (k == FIRST_SEQ) return tk == TY_ARRAY || tk == TY_FIXED || tk == TY_SLICE;
	if (k == FIRST_TEXT) return tk == TY_STR || tk == TY_STRING;
	if (k == FIRST_NUM) return type_is_num(t);
	return k == FIRST_ANY || (k != FIRST_NONE && (types.v[t].name == k || type_nominal(t) == k));
}

/* ---- finding the function: dot calls and overloads ---- */

/* d's name is shared in its module: the function declared there for a first argument of type t, or NONE */
static COLD u32 shared_pick(u32 d, TypeId t) {
	u32 m = decls.v[d].mod; StrId name = decls.v[d].name;
	if (TK(t) == TY_PTR) t = types.v[t].a;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	StrId tn = type_nominal(t);
	u32 p = tn == NONE ? NONE : module_lookup(m, op_key(name, tn));
	if (p == NONE && TK(t) == TY_STRING) p = module_lookup(m, op_key(name, S_Str));     /* a String passes as a Str */
	if (p == NONE && TK(t) == TY_FIXED) p = module_lookup(m, op_key(name, S_Slice));    /* a [N]T passes as a slice */
	if (p == NONE && (decls.v[d].flags & DF_BUILTIN)) return d;   /* len still takes all builtin containers */
	return p;
}
/* a bare call of a shared name: the first argument picks, as the receiver of the dot form does. DECL_REPORTED after an error */
static COLD u32 shared_call_pick(CallArgs actual, u32 d, u32 tok) {
	StrId name = decls.v[d].name;
	if (!actual.n) { error_at(tok, "%s is declared for several types: the first argument picks one, and this call has none", str_of(name)); return DECL_REPORTED; }
	u32 first = actual.v[0];
	TypeId t = recv_type_peek(NK(first) == N_NAMED ? NA(first) : first);
	if (TK(t) == TY_BAD) return DECL_REPORTED;
	u32 p = shared_pick(d, t);
	if (p == NONE) { error_at(tok, "no %s for %s: %s is declared for several types, none of them this one", str_of(name), type_str(t), str_of(name)); return DECL_REPORTED; }
	if (decls.v[p].mod != cur_mod && !visible(p, tok)) return DECL_REPORTED;
	return p;
}
/* a shared name with no call: which function is not said. 1 after the error */
static COLD int shared_value(u32 n, u32 d) {
	if (!decls.v[d].shared) return 0;
	StrId t = fn_shared_type(decls.v[d].node);
	error_at(NT(n), "%s is declared for several types: write the type in front, %s.%s", str_of(decls.v[d].name), str_of(t), str_of(decls.v[d].name));
	set_type(n, TYPE_BAD);
	return 1;
}

/* a function of this module wins a dot-call only if it takes the receiver's type: index_of(*Regex)
   does not hide str::index_of(Str). The receiver type's own module is next; a local function taking
   something else is still the last resort, so its argument error names it. */
/* Only the nominal name is available inside an uninstantiated generic. A concrete receiver also
   supplies the built-in conversions for String and fixed arrays. */
static u32 method_candidate(u32 module, StrId key, TypeId receiver, StrId nominal) {
	u32 d = module_lookup(module, key);
	if (d == NONE || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN)) return NONE;
	if (!decls.v[d].shared) return d;
	if (receiver != TYPE_BAD) return shared_pick(d, receiver);
	if (nominal == S_Array && (decls.v[d].flags & DF_BUILTIN)) return d;   /* Array.len uses Slice.len here too */
	return nominal != NONE ? module_lookup(module, op_key(decls.v[d].name, nominal)) : NONE;
}

/* does this module's function take the receiver? A first parameter that is not compared, ?T or *fn(), counts as taking it */
static COLD int local_takes(u32 local, TypeId base) {
	StrId kind = fn_first_kind(local);
	return kind == FIRST_NONE || first_kind_accepts(kind, base);
}

static u32 select_dot_method(u32 scope, u32 instance, StrId name, TypeId receiver, TypeId base, u32 type_decl, StrId nominal, int strict_nominal) {
	StrId key = name;
	u32 local = method_candidate(scope, key, receiver, nominal);
	StrId type_name = type_decl == NONE ? NONE : (receiver == TYPE_BAD ? decls.v[type_decl].name : types.v[base].name);
	int local_matches = local != NONE && fn_takes_named_type(local, type_name);
	if (type_decl != NONE && !local_matches) {
		u32 module = decls.v[type_decl].mod;
		u32 d = method_candidate(module, key, receiver, nominal);
		if (d != NONE && (decls.v[d].flags & DF_PUB)) return d;
	}
	/* a [N]T reads as a slice and a String as a Str, whose functions are in another module than the type's own */
	u32 module = NONE;
	if (TK(base) == TY_FIXED) module = prelude_array_mod;
	if (TK(base) == TY_STRING && types.v[TYPE_STR].decl != NONE) module = decls.v[types.v[TYPE_STR].decl].mod;
	/* Text borrows its bytes through the same []m T parameter as arrays. */
	if ((base == TYPE_STR || base == TYPE_STRING) && name == intern_c("unchecked")) module = prelude_array_mod;
	if (module != NONE && (local == NONE || !local_takes(local, base))) {
		u32 d = module_lookup(module, key);
		if (d != NONE && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB)) return d;
	}
	if (strict_nominal && !local_matches) return NONE;
	return local;
}

static u32 lookup_fn_for_dot(StrId name, TypeId recv_t) {
	TypeId base = TK(recv_t) == TY_PTR ? types.v[recv_t].a : recv_t;
	if (types.v[base].flags & TF_VARIANT) base = types.v[base].a;
	return select_dot_method(cur_mod, inst_mod, name, recv_t, base, types.v[base].decl, NONE, 0);
}

/* Editor lookup in a generic body that has no instance. Resolve against the annotated receiver. */
u32 declared_method(u32 scope, u32 type_decl, StrId name) {
	if (type_decl >= decls.n || decls.v[type_decl].kind != D_TYPE) return NONE;
	TypeId type = decls.v[type_decl].type;
	if (type >= types.n || types.v[type].decl != type_decl) type = TYPE_BAD;
	return select_dot_method(scope, scope, name, type, type, type_decl, decls.v[type_decl].name, 1);
}

/* the type name function d's first parameter is spelled with, Bag for b: *mut Bag; NONE for none */
static StrId fn_first_type_name(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return NONE;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) != N_TY_NAME) return NONE;
	return extra.v[NB(pn) + 1];
}
/* does function d take the nominal type t as its first parameter, by value or through a pointer?
   A first parameter named by a type parameter takes anything. */
static int fn_takes_named_type(u32 d, StrId name) {
	StrId first = fn_first_type_name(d);
	if (first == NONE) return 0;
	/* a function that is not generic has no type parameters to look up */
	if (decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_INSTANCE))) return name == first;
	u32 prec = decl_tparams(d, NULL);
	if (prec != NONE) for (u32 i = 0; i < extra.v[prec]; i++) if (tparam_name(prec, i) == first) return 1;
	return name == first;
}

/* the function a dot-call node names */
static u32 lookup_for_call(u32 call, StrId name, TypeId recv_t) {
	if (!(node_cfl[call] & C_USERIDX)) return lookup_fn_for_dot(name, recv_t);
	return std_impl(NX(call), recv_t);
}

/* a peek checks the place once, so it must say whether the place is going to be written:
   an index node on a user type is rewritten by the first check, to op::index or to op::index_mut */
static TypeId recv_type_peek_w(u32 r, int w) {
	/* the receiver's type without checking twice: check it once, args are checked later */
	if (NK(r) == N_MARK) { w |= (NF(r) & F_RECVMUT) != 0; r = NA(r); }   /* mut g[i].f(): written */
	if (NK(r) == N_ADDR) { w |= (NF(r) & F_MUT) != 0; r = NA(r); }
	int sup = suppress_use; suppress_use = 1;
	write_ctx = w;
	err_peeking++;
	TypeId t = check_expr(r, NONE);
	err_peeking--;
	write_ctx = 0;
	suppress_use = sup;
	return t;
}
static TypeId recv_type_peek(u32 r) { return recv_type_peek_w(r, 0); }

/* ---- prelude functions: called by bare name, picked by the first argument's type ---- */

static int bi_has_sig(int b);

/* a plain pub function of the prelude (is_digit, join, split_each), callable by its bare name; builtins are found before this */
static u32 prelude_fn(StrId name) {
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 m = prelude_modules[prelude_fn_order[i]].mod;
		if (m >= mods.n) continue;
		u32 d = module_lookup(m, name);
		if (d != NONE && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB) && !(decls.v[d].flags & DF_BUILTIN)) return d;
	}
	return NONE;
}

/* a bare name two prelude modules declare, contains(s, "x") and contains(xs, 2): the first argument's type picks */
static COLD u32 prelude_by_arg_slow(u32 first_arg, StrId name, u32 d) {
	u32 f = lookup_fn_for_dot(name, recv_type_peek(first_arg));
	return f != NONE ? f : d;
}
/* a bare name both the prelude and a used module declare, fill(mut frame, ...) with use tui and the prelude's
   fill(&mut xs, 0): the first argument's type picks, as x.fill() would; when it decides nothing, the use wins */
static COLD u32 prelude_or_use(u32 first_arg, StrId name, u32 d) {
	u32 u = use_lookup(cur_mod, name, NONE);
	if (u == NONE || u == d || decls.v[u].kind != D_FN) return d;
	u32 f = lookup_fn_for_dot(name, recv_type_peek(first_arg));
	return f == d ? d : u;
}
/* a prelude function this module's own bare name can clash with: a pub fn, or a builtin that has a signature (ptr,
   as_bytes, map's free) or is known by its own name. Not slice: only a dot-call reaches it, though str::ptr and
   str::as_bytes also work qualified */
static int prelude_bare_fn(u32 p, StrId name) {
	if (p == NONE || decls.v[p].kind != D_FN || !(decls.v[p].flags & DF_PUB)) return 0;
	if (!(decls.v[p].flags & DF_BUILTIN)) return 1;
	return bi_has_sig(decls.v[p].aux2) || (bi_ids[decls.v[p].aux2] == name && decls.v[p].aux2 != BI_SLICE);   /* map::free carries its signature */
}
/* the prelude's min[T], clamp[T], Hex.from[T] and the like count as taking numbers, so a module's own max for its
   own type stays this module's; clone, some and forget take anything */
static StrId prelude_first_kind(u32 p) {
	StrId k = fn_first_kind(p);
	int bi = (decls.v[p].flags & DF_BUILTIN) ? decls.v[p].aux2 : BI_NONE;
	return k == FIRST_ANY && bi != BI_CLONE && bi != BI_FORGET && bi != BI_SOME ? FIRST_NUM : k;
}
/* split(p: Str, ...) as the declaration starts: the name and the first parameter as written */
static COLD const char *fn_head_text(u32 d, char *buf, size_t cap) {
	u32 rec = NA(decls.v[d].node), np = extra.v[rec + 1];
	if (np == 0) { snprintf(buf, cap, "%s()", str_of(decls.v[d].name)); return buf; }
	u32 t0 = NT(extra.v[extra.v[rec]]), mod = toks.v[t0].mod, k = t0;
	for (int depth = 0; k + 1 < mods.v[mod].tok_end; k++) {
		int tk = toks.v[k + 1].kind;
		if (depth == 0 && (tk == T_COMMA || tk == T_RPAREN)) break;
		if (tk == T_LPAREN || tk == T_LBRACK) depth++;
		else if (tk == T_RPAREN || tk == T_RBRACK) depth--;
	}
	int len = (int)(toks.v[k].off + tok_len(k) - toks.v[t0].off);
	snprintf(buf, cap, "%s(%.*s%s)", str_of(decls.v[d].name), len, mods.v[mod].src + toks.v[t0].off, np > 1 ? ", ..." : "");
	return buf;
}
/* A bare name both this module and the prelude declare: the first argument's type picks, get(&b, 0) with this
   module's get(b: *Bag, ...) and get(&m, "k") on a Map. When both take that type it is an error, never a silent
   pick. Only a place is peeked, its type not depending on an expected one; for any other argument, both
   functions' first parameters are compared instead. NONE for the prelude's, which the caller then finds;
   DECL_REPORTED after the error. */
static COLD u32 prelude_or_own(u32 first_arg, StrId name, u32 own, u32 tok) {
	StrId ok = fn_first_kind(own);
	if (ok == FIRST_NONE) return own;   /* a first parameter we do not compare, *fn() or ?T: this module's */
	int any = 0;
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 m = prelude_modules[i].mod;
		if (m < mods.n && prelude_bare_fn(module_lookup(m, name), name)) { any = 1; break; }
	}
	if (!any) return own;
	u32 a = first_arg;
	while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
	int k = NK(a), place = k == N_IDENT || k == N_FIELDX || k == N_INDEX || k == N_DEREF || k == N_STR;
	TypeId t = NONE;
	if (place) {
		t = recv_type_peek(first_arg);
		if (TK(t) == TY_PTR) t = types.v[t].a;
		if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
		if (TK(t) == TY_BAD) return own;
	}
	u32 p = NONE;
	for (u32 i = 0; i < PRE_COUNT && p == NONE; i++) {
		u32 m = prelude_modules[i].mod;
		if (m >= mods.n) continue;
		u32 e = module_lookup(m, name);
		if (!prelude_bare_fn(e, name)) continue;
		StrId ek = prelude_first_kind(e);
		if (place ? first_kind_accepts(ek, t) : ek != FIRST_NONE && (ok == FIRST_ANY || ek == FIRST_ANY || ok == ek)) p = e;
	}
	if (p == NONE) return own;
	if (place && !first_kind_accepts(ok, t)) return NONE;
	char ob[160], pb[160];
	const char *m = mod_shown(decls.v[p].mod);
	error_at(tok, "%s matches both this module's %s and the prelude's %s::%s: rename this module's function, or write %s::%s to call the prelude's",
		str_of(name), fn_head_text(own, ob, sizeof ob), m, fn_head_text(p, pb, sizeof pb), m, str_of(name));
	return DECL_REPORTED;
}
static u32 prelude_by_arg(u32 first_arg, StrId name, u32 d) {
	u32 dm = toks.v[decls.v[d].tok].mod;
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 m = prelude_modules[prelude_fn_order[i]].mod;
		if (m >= mods.n || m == dm) continue;
		u32 e = module_lookup(m, name);
		if (e != NONE && e != d && decls.v[e].kind == D_FN && (decls.v[e].flags & DF_PUB) &&
				(!(decls.v[e].flags & DF_BUILTIN) || bi_has_sig(decls.v[e].aux2)))
			return prelude_by_arg_slow(first_arg, name, d);
	}
	return d;
}

/* calls between inline functions, to reject cycles: they would expand forever */
static VecU32 inline_edges;   /* pairs: caller decl, callee decl */

/* ---- inference of type arguments ---- */

/* the type an argument will have, without consuming anything yet */
static TypeId peek_arg_w(u32 a, int w);
static TypeId peek_arg(u32 a) { return peek_arg_w(a, 0); }
static TypeId peek_arg_w(u32 a, int w) {
	switch (NK(a)) {
	case N_NAMED: return peek_arg_w(NA(a), w);
	case N_MARK: return peek_arg_w(NA(a), w);
	case N_ADDR: { TypeId in = peek_arg_w(NA(a), (NF(a) & F_MUT) != 0); return in == NONE ? NONE : type_ptr(in, (NF(a) & F_MUT) != 0); }
	case N_INT: return TYPE_INT;
	case N_FLOAT: return TYPE_F64;
	case N_BLOCKEXPR: return NONE;
	case N_ARRAYLIT: if (!NB(a)) return NONE; break;   /* [] needs the parameter type, after inference */
	}
	if (is_lit(a)) return lit_default(a);
	int sup = suppress_use; suppress_use = 1;
	write_ctx = w;
	err_peeking++;
	TypeId t = check_expr(a, NONE);
	err_peeking--;
	write_ctx = 0;
	suppress_use = sup;
	return t;
}

/* binds type parameters in pattern p so that p matches the actual type a */
static void unify(TypeId p, TypeId a, TypeId *bound) {
	if (p == NONE || a == NONE || TK(a) == TY_BAD || TK(a) == TY_NEVER) return;
	Type *pt = &types.v[p], *at = &types.v[a];
	switch (pt->kind) {
	case TY_TPARAM:
		if (bound[pt->a] == NONE && at->kind != TY_NONE_LIT) bound[pt->a] = decay(a);
		return;
	case TY_PTR:
		/* *m Slice[T, m]: the mark binds m (bind_bits), so a Slice[T, mut] passed without a mark is read here; only the element binds */
		if (pt->b >= 2 && TK(pt->a) == TY_SLICE && types.v[pt->a].b == pt->b) {
			TypeId e = slice_elem_of(at->kind == TY_PTR ? at->a : a); if (e != NONE) unify(types.v[pt->a].a, e, bound); return;
		}
		unify(pt->a, at->kind == TY_PTR ? at->a : a, bound); return;   /* *T also takes a T place */
	case TY_OPT: unify(pt->a, at->kind == TY_OPT ? at->a : a, bound); return;   /* a T lifts into ?T */
	case TY_ARRAY: case TY_THREAD: case TY_CHANNEL: if (at->kind == pt->kind) unify(pt->a, at->a, bound); return;
	case TY_MAP: if (at->kind == TY_MAP) { unify(pt->a, at->a, bound); unify(pt->b, at->b, bound); } return;
	case TY_RESULT:
		if (at->kind == TY_RESULT) { unify(pt->a, at->a, bound); unify(pt->b, at->b, bound); }
		else if (type_is_error(a)) unify(pt->b, a, bound);
		else unify(pt->a, a, bound);
		return;
	case TY_FIXED: if (at->kind == TY_FIXED && at->b == pt->b) unify(pt->a, at->a, bound); return;
	case TY_FNPTR:
		if (at->kind == TY_FNPTR && at->count == pt->count) {
			for (u32 i = 0; i < pt->count; i++) unify(tfields.v[pt->fields + i].type, tfields.v[at->fields + i].type, bound);
			unify(pt->b, at->b, bound);
		}
		return;
	case TY_SLICE: {   /* a Slice parameter takes an Array, [N]T, Slice, Str or String, or a pointer to one; its mutability binds from the mark (bind_bits) */
		TypeId e = slice_elem_of(at->kind == TY_PTR ? at->a : a);
		if (e != NONE) unify(pt->a, e, bound);
		return;
	}
	case TY_STRUCT: case TY_ENUM: {
		if (pt->targs == NONE) return;
		TypeId ai = (at->flags & TF_VARIANT) ? at->a : a;
		Type *it = &types.v[ai];
		if (it->decl != pt->decl || it->targs == NONE) return;
		u32 k = extra.v[pt->targs];
		for (u32 i = 0; i < k; i++) unify(extra.v[pt->targs + 1 + i], extra.v[it->targs + 1 + i], bound);
		return;
	}
	}
}

/* placeholders T0, T1, ... for a generic declaration's parameters */
static u32 placeholders(u32 d, TypeId *out) {
	u32 prec = decl_tparams(d, NULL);
	u32 np = extra.v[prec] > 16 ? 16 : extra.v[prec];
	for (u32 i = 0; i < np; i++) out[i] = type_tparam(i);
	return np;
}

static int all_bound(u32 d, const TypeId *bound, u32 np, u32 tok, const char *what) {
	for (u32 i = 0; i < np; i++) if (bound[i] == NONE) {
		if (decls.v[d].kind == D_FN) what = fn_shown(d);
		error_at(tok, "cannot infer %s for %s: no argument says what it is", str_of(tparam_name(decl_tparams(d, NULL), i)), what);
		return 0;
	}
	return targs_kinds_ok(d, bound, np, tok);
}

/* a bad argument was already reported, and is why nothing says what a parameter is: no second error for that */
static int unbound_after_bad_arg(const TypeId *bound, u32 np, int errors_before, int bad_arg) {
	if (n_errors == errors_before && !(bad_arg && n_errors)) return 0;
	for (u32 i = 0; i < np; i++) if (bound[i] == NONE) return 1;
	return 0;
}
static int peek_is_bad(TypeId t) {
	while (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
	return t != NONE && TK(t) == TY_BAD;
}

/* f[T, U](...): the written type arguments bind the type parameters in order, all of them; 0 after an error */
static int explicit_bound(u32 n, u32 d, TypeId *bound, u32 *pntp) {
	u32 rec = NB(n), at = rec + 1 + extra.v[rec];
	u32 nt = extra.v[at];
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	const char *fname = fn_shown(d);
	if (nt != ntp) {
		error_at(NT(n), "%s takes %u type argument%s, got %u", fname, ntp, ntp == 1 ? "" : "s", nt);
		return 0;
	}
	int bad = 0;
	for (u32 i = 0; i < nt; i++) {
		bound[i] = resolve_type(extra.v[at + 1 + i]);
		if (TK(bound[i]) == TY_BAD) bad = 1;
	}
	if (!bad && !targs_kinds_ok(d, bound, nt, NT(n))) bad = 1;
	*pntp = ntp;
	return !bad;
}

/* was the argument handed over with a mut mark: &mut x, mut p, mut x.f() */
static int arg_marked_mut(u32 a) {
	while (NK(a) == N_NAMED) a = NA(a);
	if (NK(a) == N_ADDR) return (NF(a) & F_MUT) != 0;
	if (NK(a) == N_MARK) return NX(a) == MARK_MUT;
	return 0;
}
/* binds the mutability parameter a pattern *m T names from the mark on its argument: mut when marked, ro when not.
   The mark decides, not the pointer's type: a call without &mut or mut changes nothing, as everywhere */
static int bits_conflict;   /* bind_bits saw one parameter marked two ways: no instance for this call */
static void bind_bits(u32 d, TypeId p, u32 a, TypeId *bound) {
	while (p != NONE && TK(p) == TY_OPT) p = types.v[p].a;   /* ?*m T: a T lifts into ?T, the mark binds m */
	if (p == NONE || (TK(p) != TY_PTR && TK(p) != TY_SLICE) || types.v[p].b < 2) return;
	u32 k = types.v[p].b - 2;
	TypeId v = arg_marked_mut(a) ? TYPE_BITMUT : TYPE_BITRO;
	if (bound[k] == NONE) bound[k] = v;
	else if (bound[k] != v && TK(bound[k]) == TY_BIT) {
		error_at(NT(a), "%s is mut for one argument and read-only for another: mark both with mut, or neither", str_of(tparam_name(decl_tparams(d, NULL), k)));
		bits_conflict = 1;
	}
}
/* the same from a type the context expects: let p: *mut T = f(...) binds the result's *m T */
static void bind_bits_type(TypeId p, TypeId a, TypeId *bound) {
	if (p == NONE || a == NONE || TK(p) != TY_PTR || types.v[p].b < 2 || TK(a) != TY_PTR) return;
	if (bound[types.v[p].b - 2] == NONE) bound[types.v[p].b - 2] = types.v[a].b ? TYPE_BITMUT : TYPE_BITRO;
}

/* ---- the declared types of a #builtin fn, resolved once ---- */

/* Every call of a generic function resolved its declared types again, to match the arguments against, and a
   #builtin fn, which has no Sig and no instances, resolved them a second time under the type arguments. What
   that gave is kept here: per generic declaration the patterns inference matches (pat), and per #builtin and
   list of type arguments the parameters and the result. Nothing is instantiated: those parameters stay on
   sparams with no Sig in sigs that owns them, and a call fills a Sig of its own to be checked against. */
typedef struct { u32 decl; u8 pat, n, ntp; TypeId args[4]; u32 at; TypeId ret; } BSig;   /* at: a pattern's types in bsig_types, the parameters then the result; else the parameters in sparams */
static VEC(BSig) bsigs;
static VecU32 bsig_types;
static u32 *bsig_tab, bsig_cap;   /* open addressing: 1 + an index into bsigs, 0 for a free slot */
/* to spare the hashing, each 1 + an index into bsigs: the pattern entries asked for last, by declaration, and
   by builtin id the signature a call of it used last */
static struct { u32 decl, at; } bpat_last[1024];
static u32 bsig_last[BI_COUNT];

/* the slot of the entry, or the free one where it goes */
static u32 bsig_slot(u32 d, int pat, const TypeId *args, u32 n) {
	u32 h = d * 2654435761u + (u32)pat;
	for (u32 i = 0; i < n; i++) h = (h ^ args[i]) * 16777619u;
	for (h ^= h >> 15;; h++) {
		h &= bsig_cap - 1;
		if (!bsig_tab[h]) return h;
		BSig *b = &bsigs.v[bsig_tab[h] - 1];
		u32 k = 0;
		if (b->decl == d && b->pat == pat && b->n == n) while (k < n && b->args[k] == args[k]) k++;
		else k = NONE;
		if (k == n) return h;
	}
}
static BSig *bsig_get(u32 d, int pat, const TypeId *args, u32 n) {
	if (!bsig_cap || n > 4) return NULL;
	u32 at = bsig_tab[bsig_slot(d, pat, args, n)];
	return at ? &bsigs.v[at - 1] : NULL;
}
/* the kept signature of #builtin d under these type arguments, or NULL */
static BSig *bsig_kept(u32 d, const TypeId *args, u32 n) {
	u32 *last = &bsig_last[decls.v[d].aux2];
	if (*last) {
		BSig *b = &bsigs.v[*last - 1];
		u32 k = NONE;
		if (b->decl == d && b->n == n) for (k = 0; k < n && b->args[k] == args[k];) k++;
		if (k == n) return b;
	}
	BSig *b = bsig_get(d, 0, args, n);
	if (b) *last = (u32)(b - bsigs.v) + 1;
	return b;
}
static void bsig_put(u32 d, int pat, const TypeId *args, u32 n, u32 ntp, u32 at, TypeId ret) {
	if (n > 4) return;
	if ((bsigs.n + 1) * 2 > bsig_cap) {
		bsig_cap = bsig_cap ? bsig_cap * 2 : 64;
		bsig_tab = xrealloc(bsig_tab, bsig_cap * sizeof *bsig_tab);
		memset(bsig_tab, 0, bsig_cap * sizeof *bsig_tab);
		for (u32 i = 0; i < bsigs.n; i++) { BSig *b = &bsigs.v[i]; bsig_tab[bsig_slot(b->decl, b->pat, b->args, b->n)] = i + 1; }
	}
	BSig b = {d, (u8)pat, (u8)n, (u8)ntp, {0}, at, ret};
	for (u32 i = 0; i < n; i++) b.args[i] = args[i];
	vpush(bsigs, b);
	bsig_tab[bsig_slot(d, pat, args, n)] = bsigs.n;
}

/* the parameter types and the result type of generic d with its type parameters as placeholders, for inference
   to match arguments against; the number of type parameters. Kept once they resolve with nothing bad in them */
static u32 sig_patterns(u32 d, TypeId *pat, TypeId *retpat) {
	u32 rec = NA(decls.v[d].node), ps = extra.v[rec], np = extra.v[rec + 1] > 64 ? 64 : extra.v[rec + 1];
	/* what is kept was resolved with no hint: it serves a call that has none, and a #builtin's always */
	int builtin = (decls.v[d].flags & DF_BUILTIN) != 0, keep = builtin || generic_hint == NONE;
	u32 slot = d & 1023;
	if (keep) {
		BSig *kept = bpat_last[slot].at && bpat_last[slot].decl == d ? &bsigs.v[bpat_last[slot].at - 1] : bsig_get(d, 1, NULL, 0);
		if (kept) {
			bpat_last[slot].decl = d; bpat_last[slot].at = (u32)(kept - bsigs.v) + 1;
			for (u32 i = 0; i < np; i++) pat[i] = bsig_types.v[kept->at + i];
			*retpat = bsig_types.v[kept->at + np];
			return kept->ntp;
		}
	}
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	TEnv save = tenv; u32 save_mod = cur_mod; TypeId save_hint = generic_hint;
	cur_mod = decls.v[d].mod;
	if (builtin) generic_hint = NONE;
	tenv_set(decl_tparams(d, NULL), ph);
	/* the patterns only match arguments: a bad type in the signature is reported by the instance */
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0;
	for (u32 i = 0; i < np; i++) pat[i] = resolve_type(NA(extra.v[ps + i]));
	*retpat = extra.v[rec + 2] != NONE ? resolve_type(extra.v[rec + 2]) : NONE;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod; generic_hint = save_hint;
	/* a bad one is not kept: a type that was not ready for this call may be for the next */
	keep = keep && !(*retpat != NONE && type_has_bad(*retpat));
	for (u32 i = 0; i < np && keep; i++) keep = !type_has_bad(pat[i]);
	if (keep) {
		u32 at = bsig_types.n;
		for (u32 i = 0; i < np; i++) vpush(bsig_types, pat[i]);
		vpush(bsig_types, *retpat);
		bsig_put(d, 1, NULL, 0, ntp, at, NONE);
		bpat_last[slot].decl = d; bpat_last[slot].at = bsigs.n;
	}
	return ntp;
}

/* A concrete *fn annotation supplies the instance in exactly the way call arguments do.
   fnptr_of_fn and the ordinary conversion still check modes, effects and the full signature. */
static u32 fn_instance_for_pointer(u32 d, TypeId expected, u32 tok) {
	TypeId pat[64], ret, bound[16];
	u32 ntp = sig_patterns(d, pat, &ret);
	u32 np = extra.v[NA(decls.v[d].node) + 1];
	if (np != types.v[expected].count || np > 64) {
		error_at(tok, "%s is generic: write a function that calls one instance, or give its matching *fn type", str_of(decls.v[d].name));
		return NONE;
	}
	for (u32 i = 0; i < ntp; i++) bound[i] = NONE;
	for (u32 i = 0; i < np; i++) {
		TypeId actual = tfields.v[types.v[expected].fields + i].type;
		unify(pat[i], actual, bound);
		bind_bits_type(pat[i], actual, bound);
	}
	if (ret != NONE) { unify(ret, types.v[expected].b, bound); bind_bits_type(ret, types.v[expected].b, bound); }
	if (!all_bound(d, bound, ntp, tok, NULL)) return NONE;
	return instantiate_fn(d, bound, ntp, tok);
}

/* The parameters of #builtin d under these type arguments, resolved and pushed on sparams to stay; the result
   type in *ret. Kept for the next call when all of it resolved cleanly: a bad one reports again at each call. */
static COLD u32 bsig_resolve(u32 d, const TypeId *bound, u32 ntp, TypeId *ret) {
	u32 rec = NA(decls.v[d].node), ps = extra.v[rec], np = extra.v[rec + 1], rn = extra.v[rec + 2];
	int errors_before = n_errors;
	TEnv save = tenv; u32 save_mod = cur_mod; TypeId save_hint = generic_hint;
	cur_mod = decls.v[d].mod; generic_hint = NONE;
	if (ntp) tenv_set(decl_tparams(d, NULL), bound); else tenv.n = 0;
	u32 pstart = sparams.n;
	for (u32 i = 0; i < np; i++) {
		u32 p = extra.v[ps + i];
		TypeId pt = resolve_type(NA(p));
		SigParam sp = {TOKSTR(NT(p)), pt, (NF(p) & F_OWN) ? 1 : 0, NB(p), NT(p), NONE, 0};
		sp.mut = (NF(p) & F_MUT) ? 1 : 0;
		vpush(sparams, sp);
	}
	*ret = rn == NONE ? TYPE_NOTHING : resolve_type(rn);
	tenv = save; cur_mod = save_mod; generic_hint = save_hint;
	int clean = n_errors == errors_before && !type_has_bad(*ret);
	for (u32 i = 0; i < np && clean; i++) clean = !type_has_bad(sparams.v[pstart + i].type);
	if (clean) bsig_put(d, 0, bound, ntp, ntp, pstart, *ret);
	return pstart;
}

/* type parameters a constructor call `Box[Ship].of(8)` already binds, for infer_call to take once */
static TypeId ctor_seed[16];
static int ctor_seeded;

/* is t std/iterator's Iter[S, T], or a pointer to one */
static int is_iter_type(TypeId t) {
	if (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
	if (t == NONE || TK(t) != TY_STRUCT || types.v[t].decl == NONE) return 0;
	Decl *td = &decls.v[types.v[t].decl];
	return mods.v[td->mod].is_std && !strcmp(str_of(mods.v[td->mod].std_name), "iterator") && !strcmp(str_of(td->name), "Iter");
}
/* An Iter[S, T] parameter takes anything with an iterator::iter: the argument a of type at becomes iterator::iter(a), so S
   and T bind from what that returns. The node to pass, NONE when at has no iterator::iter. */
static u32 iter_arg(u32 a, TypeId at) {
	return std_impl(H_ITER, at) == NONE ? NONE : mk_hook_call(NT(a), H_ITER, a, NULL, 0);
}

/* the type arguments a call of generic function d binds: the written ones, or those the arguments and the
   expected type decide; 0 after an error */
static int infer_bound(CallArgs actual, u32 n, u32 d, TypeId exp, TypeId *bound, u32 *pntp) {
	int seeded = ctor_seeded;
	ctor_seeded = 0;
	if (NF(n) & F_TARGS) return explicit_bound(n, d, bound, pntp);
	/* before anything is resolved or peeked at: a constructor call inside an argument seeds its own */
	if (seeded) memcpy(bound, ctor_seed, sizeof ctor_seed);
	else for (u32 i = 0; i < 16; i++) bound[i] = NONE;
	u32 node = decls.v[d].node, rec = NA(node);
	u32 ps = extra.v[rec], np = extra.v[rec + 1] > 64 ? 64 : extra.v[rec + 1];
	TypeId pat[64], retpat;
	u32 ntp = sig_patterns(d, pat, &retpat);
	/* match arguments to parameters as check_args does: positional first, then named */
	u32 res[64]; for (u32 i = 0; i < np; i++) res[i] = NONE;
	u32 from[64] = {0};   /* the argument each parameter got, in source order */
	u32 pos = 0;
	for (u32 i = 0; i < actual.n; i++) {
		u32 a = actual.v[i];
		if (NK(a) == N_NAMED) {
			for (u32 j = 0; j < np; j++) if (TOKSTR(NT(extra.v[ps + j])) == TOKSTR(NT(a))) { res[j] = NA(a); from[j] = i; }
		} else if (pos < np) { from[pos] = i; res[pos++] = a; }
	}
	int errors_before = n_errors, bad_arg = 0;
	u32 receiver = actual.n - extra.v[NB(n)];
	for (u32 j = 0; j < np; j++) if (res[j] != NONE && TK(pat[j]) != TY_BLOCK && TK(pat[j]) != TY_TEXT) {
		TypeId at = peek_arg(res[j]);
		/* an Iter parameter given something else; not a dot-call's receiver, its type is what found the function */
		if ((j || !receiver) && is_iter_type(pat[j]) && at != NONE && !is_iter_type(at) && !peek_is_bad(at) && TK(at) != TY_NEVER) {
			u32 it = iter_arg(res[j], at);
			if (it == NONE) {
				const char *hint = TK(TK(at) == TY_PTR ? types.v[at].a : at) == TY_MAP ? ": pass its keys() or its values()" : "";
				error_at(NT(res[j]), "no #impl(iterator::iter) for %s%s", type_str(at), hint);
				return 0;
			}
			/* keep the implicit receiver out of the stored argument record */
			u32 i = from[j], slot = NB(n) + 1 + i - receiver;
			if (NK(actual.v[i]) == N_NAMED) NA(actual.v[i]) = it; else { actual.v[i] = it; extra.v[slot] = it; }
			res[j] = it;
			at = peek_arg(it);
		}
		bad_arg |= peek_is_bad(at);
		TypeId p = pat[j];
		if (TK(p) == TY_SLICE && at != NONE && (!types.v[p].b || (types.v[p].b >= 2 && !arg_marked_mut(res[j])))) {
			/* Bind T from what indexing this read-only view yields. */
			TypeId elem = slice_elem_of(TK(at) == TY_PTR ? types.v[at].a : at);
			if (elem != NONE) {
				p = types.v[p].a;
				at = type_strip_mut(elem);
			}
		}
		unify(p, at, bound);
	}
	bits_conflict = 0;
	for (u32 j = 0; j < np; j++) if (res[j] != NONE) bind_bits(d, pat[j], res[j], bound);
	if (bits_conflict) return 0;
	/* a parameter only the return type mentions comes from the type the context expects */
	if (exp != NONE) for (u32 i = 0; i < ntp; i++) if (bound[i] == NONE) { unify(retpat, exp, bound); bind_bits_type(retpat, exp, bound); break; }
	if (unbound_after_bad_arg(bound, ntp, errors_before, bad_arg)) return 0;
	if (!all_bound(d, bound, ntp, NT(n), NULL)) return 0;   /* a function: all_bound names it */
	*pntp = ntp;
	return 1;
}

/* the instance a call of generic function d needs, from its arguments */
static u32 infer_call(CallArgs actual, u32 n, u32 d, TypeId exp) {
	TypeId bound[16]; u32 ntp;
	if (!infer_bound(actual, n, d, exp, bound, &ntp)) return NONE;
	return instantiate_fn(d, bound, ntp, NT(n));
}

/* a constructor of a generic struct, or of a variant of a generic enum, without type
   arguments: Pair(a = 1, b = "x"), Tree.Leaf(5). The arguments decide the instance. */
static TypeId infer_constructor(u32 tyname, u32 d, u32 *cargs, u32 nargs, TypeId exp) {
	TypeId hint = exp;
	if (hint != NONE && TK(hint) == TY_OPT) hint = types.v[hint].a;
	if (hint != NONE && (types.v[hint].flags & TF_VARIANT)) hint = types.v[hint].a;
	if (hint != NONE && types.v[hint].decl == d && types.v[hint].targs != NONE) {
		TypeId save = generic_hint; generic_hint = hint;
		TypeId t = resolve_type_name(tyname, 1);
		generic_hint = save;
		return t;
	}
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	u32 save_mod = cur_mod; cur_mod = decls.v[d].mod;
	int q = errors_quiet, dc = diag_collect, ne = n_errors;   /* a pattern: the instance reports a bad field type */
	errors_quiet = 1; diag_collect = 0;
	TypeId pinst = instantiate_type(d, ph, ntp, NT(tyname));
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	cur_mod = save_mod;
	/* the pattern of the constructed type: the instance, or its variant */
	TypeId pt = pinst;
	u32 rec = NB(tyname), nn = extra.v[rec];
	if (nn > 1) {
		pt = tfield_type(pinst, extra.v[rec + 2], NULL, NULL);
		if (pt == NONE) {
			error_at(NT(tyname), "%s has no variant %s", str_of(decls.v[d].name), str_of(extra.v[rec + 2]));
			return TYPE_BAD;
		}
	}
	TypeId bound[16]; for (u32 i = 0; i < 16; i++) bound[i] = NONE;
	type_layout(pt, NONE);
	int errors_before = n_errors, bad_arg = 0;
	for (u32 i = 0; i < nargs; i++) {
		u32 a = cargs[i];
		TypeId ft = NONE;
		if (NK(a) == N_NAMED) ft = tfield_type(pt, TOKSTR(NT(a)), NULL, NULL);
		else if (types.v[pt].count == 1 && i == 0) ft = tfields.v[types.v[pt].fields].type;
		if (ft != NONE) { TypeId at = peek_arg(a); bad_arg |= peek_is_bad(at); unify(ft, at, bound); bind_bits(d, ft, a, bound); }
	}
	if (unbound_after_bad_arg(bound, ntp, errors_before, bad_arg)) return TYPE_BAD;
	if (!all_bound(d, bound, ntp, NT(tyname), str_of(decls.v[d].name))) return TYPE_BAD;
	save_mod = cur_mod; cur_mod = decls.v[d].mod;
	TypeId inst = instantiate_type(d, bound, ntp, NT(tyname));
	cur_mod = save_mod;
	TypeId save = generic_hint; generic_hint = inst;
	TypeId t = resolve_type_name(tyname, 1);
	generic_hint = save;
	return t;
}

/* a bare generic type name a use brings in: the node becomes qualified, as if written so */
static COLD u32 generic_type_used(u32 tyname) {
	if (NA(tyname) != NONE) return NONE;
	u32 d = use_lookup(cur_mod, extra.v[NB(tyname) + 1], NONE);
	if (d == NONE || decls.v[d].kind != D_TYPE || !(decls.v[d].flags & DF_GENERIC)) return NONE;
	nodes.v[tyname].a = intern_c(mod_shown(decls.v[d].mod));
	return d;
}

/* the declaration a type name's first segment names, if it is generic */
static u32 generic_type_decl(u32 tyname) {
	if (NK(tyname) == N_TY_RESOLVED) return NONE;
	u32 rec = NB(tyname);
	if (extra.v[rec + 1 + extra.v[rec]] != 0) return NONE;   /* has type arguments */
	u32 mod = cur_mod;
	if (NA(tyname) != NONE && (mod = qual_module(cur_mod, NA(tyname))) == NONE) return NONE;
	u32 d = module_lookup(mod, extra.v[rec + 1]);
	if (d != NONE && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_GENERIC)) return d;
	return d == NONE && parsed_use ? generic_type_used(tyname) : NONE;
}

/* ---- finishing a call: a user function, a builtin that has a signature ---- */

static TypeId finish_user_call_in(CallArgs actual, u32 n, u32 d, TypeId exp) {
	mark_fn_used(d);
	int marked = in_unsafe;   /* the #unsafe mark, taken before inference peeks at nested calls */
	in_unsafe = 0;
	if ((NF(n) & F_TARGS) && !(decls.v[d].flags & DF_GENERIC)) {
		error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(decls.v[d].name));
		check_args_loose(actual, 0, 1);
		in_unsafe = 0;
		return set_type(n, TYPE_BAD);
	}
	if (decls.v[d].flags & DF_GENERIC) {
		u32 d2 = infer_call(actual, n, d, exp);
		if (d2 == NONE) { check_args_loose(actual, 0, 1); in_unsafe = 0; return set_type(n, TYPE_BAD); }
		d = d2;
	}
	if (sigs.v[decls.v[d].aux].is_inline && fsig && sigs.v[fsig_id].is_inline) {
		vpush(inline_edges, sigs.v[fsig_id].decl); vpush(inline_edges, d); vpush(inline_edges, NT(n));
	}
	Sig *s = &sigs.v[decls.v[d].aux];
	const char *fname = fn_shown(d);
	if (s->is_extern && !marked) error_at(NT(n), "%s is extern, write #unsafe %s(...)", fname, fname);
	check_alloc_effect(n, s->is_alloc, fname);
	if (s->is_unsafe && !marked) error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", fname, fname);
	u32 site = NONE;
	if (s->is_inline) { node_cfl[n] |= C_INLINE; site = paste_site(d); }
	int from_for = for_node_cur != NONE;
	if (from_for) for_paste = site;
	if (s->is_inline && !from_for) {
		TypeId last = s->np ? sparams.v[s->pstart + s->np - 1].type : NONE;
		(void)last;
	}
	node_ref[n] = d;
	u32 fb = for_block_body; u32 fnode = for_node_cur;
	for_node_cur = NONE;
	/* not node_aux[n] = check_args(...): checking a block can add nodes and move node_aux */
	CheckedArgs args = check_args(actual, n, s, fname, from_for && s->is_inline, site);
	node_aux[n] = args.rec;
	for_block_body = fb; (void)fnode;
	TypeId rt = sigs.v[decls.v[d].aux].ret;
	if (args.missing_block) return set_type(n, TYPE_BAD);   /* nothing further about its value */
	if (TK(rt) == TY_NEVER) reach = 0;
	return set_type(n, rt);
}

static TypeId dispatch_hook(CallArgs actual, u32 n, u32 hook, TypeId exp);
static TypeId finish_user_call(CallArgs actual, u32 n, u32 d, TypeId exp) {
	if (is_hook_decl(d)) return dispatch_hook(actual, n, d, exp);
	int before = n_errors;
	lint_call(n, d, actual.v, actual.n);
	StrId name = decls.v[d].name;
	int local = decls.v[d].mod == cur_mod && NK(n) == N_CALL && NK(NA(n)) == N_IDENT;
	TypeId t = finish_user_call_in(actual, n, d, exp);
	if (inst_ctx != NONE && !inst_ctx_type) lint_protocol_call(d, actual.v, actual.n);
	if (local && n_errors > before) {
		u8 order[PRE_COUNT];
		memcpy(order, prelude_hint_order, sizeof order);
		if (extra.v[NB(n)] > 0) {   /* the first argument's type names the module to try first: map::get for a Map */
			TypeId t = node_type[extra.v[NB(n) + 1]];
			if (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
			u32 tm = t != NONE && types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
			for (u32 i = 1; i < PRE_COUNT; i++) {
				if (order[i] == PRE_CORE || prelude_modules[order[i]].mod != tm) continue;
				u8 first = order[0]; order[0] = order[i]; order[i] = first;
			}
		}
		for (u32 i = 0; i < PRE_COUNT; i++) {
			u32 m = prelude_modules[order[i]].mod;
			u32 p = module_lookup(m, name);
			if (p != NONE && decls.v[p].kind == D_FN) {
				note_at(NT(n), "%s here is this module's function; to call the prelude function, write %s::%s(...)",
					str_of(name), mod_shown(m), str_of(name));
				break;
			}
		}
	}
	return t;
}

/* the builtins whose declaration carries a real signature, and whose calls are checked against it */
static const unsigned char bi_sig[BI_COUNT] = {
	[BI_PTR] = 1, [BI_FROM_PTR] = 1, [BI_AS_BYTES] = 1, [BI_AS_BYTES_MUT] = 1, [BI_BYTE_SIZE] = 1, [BI_FREE] = 1,
	[BI_THREAD_JOIN] = 1, [BI_THREAD_DETACH] = 1, [BI_CHAN_MAKE] = 1, [BI_CHAN_SEND] = 1, [BI_CHAN_RECV] = 1, [BI_CHAN_TRY_RECV] = 1, [BI_CHAN_CLOSE] = 1,
	[BI_CHAN_LEN] = 1, [BI_CHAN_EACH] = 1, [BI_SORT] = 1, [BI_SORT_BY] = 1,
};
static int bi_has_sig(int b) { return bi_sig[b]; }
/* the declaration of such a builtin, for a call that reached it by its name alone: sort(&mut xs) */
static u32 sig_builtin_decl(int b) {
	if (!bi_has_sig(b)) return NONE;
	u32 d = module_lookup(prelude_array_mod, bi_ids[b]);
	return d != NONE && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_BUILTIN) && (int)decls.v[d].aux2 == b ? d : NONE;
}

static void check_stack_escape(u32 val, TypeId t, u32 place, u32 tok);
static void check_launder(u32 n, TypeId t, u32 tok);
static void sort_rules(int bi, u32 n, TypeId et);
/* does a value of t own buffers a channel copies (a Str, String, Array or Map inside)? pointers are kept */
static int holds_buffers(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_STR: case TY_STRING: case TY_ARRAY: case TY_MAP: return 1;
	case TY_OPT: case TY_FIXED: return holds_buffers(ty->a);
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (holds_buffers(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* what the signatures of std/thread's builtins cannot say. res: the argument nodes in parameter order */
static void thread_rules(int bi, u32 n, u32 res, TypeId rt, u32 bytes_default) {
	if (bi == BI_CHAN_MAKE && TK(rt) == TY_CHANNEL) {
		TypeId mt = types.v[rt].a;
		if (holds_buffers(mt) && extra.v[res + 1] == bytes_default)
			error_at(NT(n), "%s holds memory: give the channel room for what its messages hold, make(cap, bytes = n)", type_str(rt));
	}
	if (bi == BI_CHAN_SEND) {
		/* like a push: the message outlives the function, a pointer to a local cannot go */
		u32 x = extra.v[res + 1];
		TypeId t = node_type[x];
		if (t != NONE) { check_launder(x, t, NT(x)); check_stack_escape(x, t, NONE, NT(x)); }
	}
	if (bi == BI_THREAD_DETACH) {
		/* nobody joins a detached thread: an own result would be dropped, and a pointer into this frame
		   may outlive it */
		u32 x = extra.v[res];
		TypeId t = node_type[x];
		if (t == NONE || TK(t) != TY_THREAD) return;
		if (type_is_own(types.v[t].a))
			error_at(NT(n), "cannot detach %s: its result is own, so join it", type_str(t));
		check_stack_escape(x, t, NONE, NT(x));
	}
}

/* A call of a #builtin fn declared with a real signature. It is checked against that signature as a call
   of a generic fn is: the type parameters are bound from the written type arguments, a constructor's type,
   the arguments and the expected type, and the parameters resolved under them; the arguments get the same
   modes, marks and messages as any call's. Nothing is instantiated: the Sig exists for this call only.
   Then the call goes to gen as a builtin, its arguments in parameter order. */
static TypeId finish_builtin_sig_call(CallArgs actual, u32 n, u32 d, TypeId exp) {
	int bi = (int)decls.v[d].aux2;
	int marked = in_unsafe;
	in_unsafe = 0;
	const char *fname = fn_shown(d);
	if (bi == BI_SORT && actual.n == 2 && NK(actual.v[1]) == N_BLOCKEXPR) {
		error_at(NT(n), "sort takes one argument: a comparator goes to mut arr.sort_by({ a, b => ... })");
		check_args_loose(actual, 0, 1);
		return set_type(n, TYPE_BAD);
	}
	if (bi == BI_FREE && actual.n > 0) {
		/* the call is the [plain T] case; an Array of own elements has the loop, which hands them out */
		u32 a0 = actual.v[0];
		while (NK(a0) == N_MARK || NK(a0) == N_ADDR) a0 = NA(a0);
		TypeId at = recv_type_peek(a0);
		if (at != NONE && TK(at) == TY_PTR) at = types.v[at].a;
		if (at != NONE && TK(at) == TY_ARRAY && type_is_own(types.v[at].a)) {
			error_at(NT(n), "%s holds own values: hand them out as the buffer goes, for x in free(own a, mut allocator) { ... }", type_str(at));
			/* free(own a, ...) moves a: no second error that it was never consumed */
			u32 first = actual.v[0];
			int moved = NK(first) == N_MARK && NX(first) == MARK_OWN;
			if (moved) check_value(first, NONE, MV_MOVE);
			check_args_loose(actual, moved, 1);
			return set_type(n, TYPE_BAD);
		}
		if (at != NONE && TK(at) == TY_MAP && type_is_own(types.v[at].b)) {
			error_at(NT(n), "%s holds own values: hand them out as the tables go, for k, v in free(own m, mut allocator) { ... }", type_str(at));
			u32 first = actual.v[0];
			int moved = NK(first) == N_MARK && NX(first) == MARK_OWN;
			if (moved) check_value(first, NONE, MV_MOVE);
			check_args_loose(actual, moved, 1);
			return set_type(n, TYPE_BAD);
		}
	}
	u32 node = decls.v[d].node, np = extra.v[NA(node) + 1];
	TypeId bound[16]; u32 ntp = 0;
	if (decls.v[d].flags & DF_GENERIC) {
		if (!infer_bound(actual, n, d, exp, bound, &ntp)) { check_args_loose(actual, 0, 1); return set_type(n, TYPE_BAD); }
	} else if (NF(n) & F_TARGS) {
		error_at(NT(n), "%s is not generic, it takes no type arguments", fname);
		check_args_loose(actual, 0, 1);
		return set_type(n, TYPE_BAD);
	}
	/* the parameters under these type arguments: kept from an earlier call, or resolved now. The Sig is this
	   call's own and never in sigs: a function instantiated inside an argument puts its own there, to stay */
	BSig *kept = bsig_kept(d, bound, ntp);
	Sig s = {0};
	s.pstart = kept ? kept->at : bsig_resolve(d, bound, ntp, &s.ret);
	if (kept) s.ret = kept->ret;
	s.np = np; s.node = node; s.decl = d; s.local_first = s.local_end = NONE; s.link = NONE;
	s.is_alloc = (NF(node) & F_ALLOCFN) != 0;
	s.is_unsafe = (NF(node) & F_UNSAFEFN) != 0;
	check_alloc_effect(n, s.is_alloc, fname);
	if (s.is_unsafe && !marked) error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", fname, fname);
	u32 fb = for_block_body; for_node_cur = NONE;
	u32 res = check_args(actual, n, &s, fname, 0, NONE).rec;
	for_block_body = fb;
	TypeId rt = s.ret;
	/* a builtin has no Sig of its own, so nothing checked its defaults: a default argument stands for itself in res */
	for (u32 j = 0; j < np; j++) {
		SigParam *sp = &sparams.v[s.pstart + j];
		if (sp->def != NONE && extra.v[res + j] == sp->def) {
			u32 save = cur_mod; cur_mod = decls.v[d].mod;
			check_value(sp->def, sp->type, MV_BORROW);
			cur_mod = save;
		}
	}
	u32 second_def = np > 1 ? sparams.v[s.pstart + 1].def : NONE;
	/* a missing argument is NONE in res, and was reported: no record then, and none of the rules below,
	   as everything that walks a builtin's arguments expects each one there */
	int have_all = 1;
	for (u32 j = 0; j < np; j++) if (extra.v[res + j] == NONE) have_all = 0;
	/* gen reads the arguments as a builtin call's: a count, then one node per parameter */
	if (have_all) {
		u32 arec = extra.n;
		vpush(extra, np);
		for (u32 j = 0; j < np; j++) vpush(extra, extra.v[res + j]);
		node_aux[n] = arec;
	}
	node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)bi;
	if (have_all && bi >= BI_THREAD_JOIN && bi <= BI_CHAN_EACH) thread_rules(bi, n, res, rt, second_def);
	if (have_all && (bi == BI_SORT || bi == BI_SORT_BY)) sort_rules(bi, n, bound[0]);

	if (TK(rt) == TY_NEVER) reach = 0;
	return set_type(n, rt);
}

/* the builtins that exist only as for-loop sources, called as a loop's iterator */
static int bi_loop_only(int b) { return b == BI_CHAN_EACH; }

/* a call of the builtin that declaration d stands for, from a dot-call or a qualified name */
static TypeId call_builtin_decl(CallArgs actual, u32 n, u32 d, TypeId exp, int mark, int via_dot) {
	int b = (int)decls.v[d].aux2;
	lint_call(n, d, actual.v, actual.n);
	if (bi_loop_only(b)) {
		error_at(NT(n), "%s hands out each element: write for x in %s(...) { ... }", str_of(decls.v[d].name), str_of(decls.v[d].name));
		check_args_loose(actual, 0, 1);
		return set_type(n, TYPE_BAD);
	}
	in_unsafe = mark;
	if (bi_has_sig(b)) return finish_builtin_sig_call(actual, n, d, exp);
	node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b;
	(void)via_dot;
	return check_builtin(actual, n, b, exp, d, NONE);
}

/* ---- calls on a type, and through a *fn value ---- */

/* the return type of declaration d, with its type parameters (if any) as placeholders */
static TypeId fn_ret_pattern(u32 d, TypeId *ph, u32 *ntp) {
	if (!(decls.v[d].flags & DF_GENERIC)) {
		*ntp = 0;
		if (decls.v[d].flags & DF_BUILTIN) {   /* has no Sig: read its result type off the declaration */
			u32 ret = extra.v[NA(decls.v[d].node) + 2], save_mod = cur_mod;
			cur_mod = decls.v[d].mod;
			TypeId r = ret != NONE ? resolve_type(ret) : TYPE_NOTHING;
			cur_mod = save_mod;
			return r;
		}
		return sigs.v[decls.v[d].aux].ret;
	}
	u32 ret = extra.v[NA(decls.v[d].node) + 2];
	*ntp = placeholders(d, ph);
	TEnv save = tenv; u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	tenv_set(decl_tparams(d, NULL), ph);
	int q = errors_quiet, dc = diag_collect, ne = n_errors;   /* a pattern: the instance reports a bad type */
	errors_quiet = 1; diag_collect = 0;
	TypeId r = ret != NONE ? resolve_type(ret) : TYPE_NOTHING;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod;
	return r;
}

/* T, or what a constructor wraps T in: ?T and T | E */
static TypeId ctor_base(TypeId r) {
	Type *t = &types.v[r];
	return t->kind == TY_OPT || t->kind == TY_RESULT ? t->a : r;
}
static int is_type_of_decl(TypeId t, u32 d) {
	Type *ty = &types.v[t];
	return (ty->kind == TY_STRUCT || ty->kind == TY_ENUM || ty->kind == TY_STR || ty->kind == TY_STRING || ty->kind == TY_ARRAY ||
		ty->kind == TY_SLICE || ty->kind == TY_MAP || ty->kind == TY_THREAD || ty->kind == TY_CHANNEL) && !(ty->flags & TF_VARIANT) && ty->decl == d;
}

/* a type node of d's signature, resolved: a generic's in placeholders, quietly, as fn_ret_pattern */
static TypeId fn_type_pattern(u32 d, u32 tnode) {
	if (tnode == NONE) return TYPE_NOTHING;
	TypeId ph[16];
	TEnv save = tenv; u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	if (decls.v[d].flags & DF_GENERIC) { placeholders(d, ph); tenv_set(decl_tparams(d, NULL), ph); }
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0;
	TypeId r = resolve_type(tnode);
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod;
	return r;
}
/* the declaration of the struct or enum t is, or holds through pointers, slices, arrays and options; NONE for others */
static u32 nominal_decl(TypeId t) {
	for (int k = 0; k < 8; k++) {
		Type *ty = &types.v[t];
		if (ty->kind == TY_PTR || ty->kind == TY_SLICE || ty->kind == TY_ARRAY || ty->kind == TY_OPT) { t = ty->a; continue; }
		if ((ty->kind == TY_STRUCT || ty->kind == TY_ENUM) && !(ty->flags & TF_VARIANT)) return ty->decl;
		return NONE;
	}
	return NONE;
}

/* a first parameter the function works on, x.f(): a struct, enum or container, or a pointer to one; an allocator
   is how a constructor makes its value, not what it works on */
static TypeId rule_allocator = NONE;   /* allocator_type(), asked once */
static int is_receiver(TypeId t) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	Type *ty = &types.v[t];
	if (t == rule_allocator) return 0;
	switch (ty->kind) {
	case TY_STRUCT: case TY_ENUM: case TY_STR: case TY_STRING: case TY_ARRAY: case TY_SLICE: case TY_FIXED: case TY_MAP:
	case TY_THREAD: case TY_CHANNEL: return 1;
	default: return 0;
	}
}


/* fn zero() -> Point in Point's module is an error: what makes a Point is declared on it, fn Point.zero(), so every
   call names the type it makes. A function with a receiver (fn allocator(a: *mut Arena) -> Allocator) or one that
   takes a Point (fn lerp(t: f32, a: Point, b: Point) -> Point) works on a value and stays plain; so do hook implementations. */
/* the type of this module that plain fn d makes, or NONE */
static u32 makes_own_type(u32 d) {
	Decl *dd = &decls.v[d];
	u32 n = dd->node;
	if (dd->kind != D_FN || NK(n) != N_FN || NB(n) || (NX(n) == FN_IMPL || NX(n) == FN_DECL) || dd->name == S_main) return NONE;
	/* a test_ fn of a _test file is named by pomar test, not called: collect_tests says what it must return */
	if (mods.v[toks.v[dd->tok].mod].is_test && !strncmp(str_of(dd->name), "test_", 5)) return NONE;
	TypeId ph[16]; u32 ntp;
	TypeId pat = fn_ret_pattern(d, ph, &ntp);
	Type *rt = &types.v[ctor_base(pat)];   /* the result itself: a function handing back a *Point or a [Point] makes none */
	if ((rt->kind != TY_STRUCT && rt->kind != TY_ENUM) || (rt->flags & TF_VARIANT)) return NONE;
	u32 td = rt->decl;
	if (td == NONE || decls.v[td].mod != dd->mod || decls.v[td].kind != D_TYPE) return NONE;
	u32 rec = NA(n), np = extra.v[rec + 1];
	if (np && is_receiver(fn_type_pattern(d, NA(extra.v[extra.v[rec]])))) return NONE;
	for (u32 i = 0; i < np; i++) if (nominal_decl(fn_type_pattern(d, NA(extra.v[extra.v[rec] + i]))) == td) return NONE;
	return td;
}

static void plain_fn_makes_own_type(u32 d) {
	u32 td = makes_own_type(d);
	if (td == NONE) return;
	const char *ty = str_of(decls.v[td].name), *fn = str_of(decls.v[d].name);
	TypeId ph[16]; u32 ntp;
	error_at(NT(decls.v[d].node), "%s returns %s, a type of this module: declare it on the type, fn %s.%s(...), and call it as %s.%s(...), so the call names what it makes; a function of a value stays plain, fn %s(x: X, ...)",
		fn, type_str(fn_ret_pattern(d, ph, &ntp)), ty, fn, ty, fn, fn);
}

/* fn Point.zero(): Point is a type of this module, and the function makes one: it returns Point, ?Point or Point | E */
static void check_type_fns(u32 nd) {
	rule_allocator = allocator_type();
	for (u32 d = 0; d < nd; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind != D_FN || (dd->flags & DF_INSTANCE) || NK(dd->node) != N_FN) continue;
		u32 n = dd->node;
		if (!NB(n)) { plain_fn_makes_own_type(d); continue; }
		StrId owner = TOKSTR(NB(n)), fname = TOKSTR(NT(n));
		u32 td = module_lookup(dd->mod, owner);
		int ctor = NB(n) == NT(n);   /* fn Point(...): the constructor */
		if (ctor && (td == NONE || decls.v[td].kind != D_TYPE || decls.v[td].mod != dd->mod)) {
			error_at(NB(n), "fn %s: %s is not a type declared in this module; a constructor is declared in its type's module, and a function's name starts with a small letter",
				str_of(owner), str_of(owner));
			continue;
		}
		/* Class(3) on an enum reads the tag number, so a fn Class would never be called */
		if (ctor && NK(decls.v[td].node) == N_ENUM) {
			error_at(NB(n), "fn %s: %s is an enum, %s(n) makes the variant with tag number n; name this function, fn %s.name(...)",
				str_of(owner), str_of(owner), str_of(owner), str_of(owner));
			continue;
		}
		if (td == NONE || decls.v[td].kind != D_TYPE || decls.v[td].mod != dd->mod) {
			error_at(NB(n), "fn %s.%s: %s is not a type declared in this module; a function is declared on a type in that type's module",
				str_of(owner), str_of(fname), str_of(owner));
			continue;
		}
		if (!strcmp(str_of(fname), "with_fields")) {
			error_at(NT(n), "with_fields is built in: %s.with_fields(field = value, ...) builds a %s from its fields; name this function something else",
				str_of(owner), str_of(owner));
			continue;
		}
		TypeId ph[16]; u32 ntp;
		TypeId pat = fn_ret_pattern(d, ph, &ntp);
		if (TK(pat) == TY_BAD) continue;
		if (ctor && !is_type_of_decl(ctor_base(pat), td))
			error_at(NT(n), "fn %s returns %s: a type's constructor makes one, it returns %s, ?%s or %s | E",
				str_of(owner), type_str(pat), str_of(owner), str_of(owner), str_of(owner));
		else if (!is_type_of_decl(ctor_base(pat), td))
			error_at(NT(n),
				"fn %s.%s returns %s: a function declared on a type makes one, it returns %s, ?%s or %s | E; a function of a value is fn %s(x: %s)",
				str_of(owner), str_of(fname), type_str(pat), str_of(owner), str_of(owner), str_of(owner), str_of(fname), str_of(owner));
	}
}

/* ---- check_type_call: Type.name(...) ---- */
/* Type.fn(args): fn is declared next to the type and returns it, or ?T, or T | E.
   The type arguments written before the dot bind those of the function's result. */
static TypeId check_type_call(CallArgs actual, u32 n, TypeId exp, int mark) {
	u32 recv = NA(n), tyname = NA(recv);
	StrId fname = TOKSTR(NT(n));
	u32 rec = NB(tyname), nn = extra.v[rec];
	StrId first = extra.v[rec + 1];
	u32 nargs = extra.v[rec + 1 + nn];
	u32 mod = cur_mod;
	if (NA(tyname) != NONE) {
		mod = lookup_import(cur_mod, NA(tyname), NT(tyname));
		if (mod == NONE) { check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD); }
	} else for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		error_at(NT(tyname), "%s is a type parameter, it has no constructor functions", str_of(first));
		check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	u32 td = module_lookup(mod, first);
	/* Str, Array and Map are in every module: their declarations are in the prelude */
	if (td == NONE && first == S_Str && NA(tyname) == NONE && prelude_mod != NONE) { td = module_lookup(prelude_mod, S_Str); mod = prelude_mod; }
	if (td == NONE && first == S_Array && NA(tyname) == NONE && array_decl != NONE) { td = array_decl; mod = prelude_array_mod; }
	if (td == NONE && first == S_Map && NA(tyname) == NONE && map_decl != NONE) { td = map_decl; mod = prelude_map_mod; }
	if (td == NONE && first == S_String && NA(tyname) == NONE && string_decl != NONE) { td = string_decl; mod = prelude_string_mod; }
	/* as type_name_missing: a use's type, else a pub type of the prelude (Fixed.from, Hex.from) */
	if (td == NONE && NA(tyname) == NONE && parsed_use) {
		u32 u = use_lookup(cur_mod, first, NT(tyname));
		if (u != NONE && decls.v[u].kind == D_TYPE) { td = u; mod = decls.v[u].mod; }
	}
	if (td == NONE && NA(tyname) == NONE) {
		td = prelude_type_except(first, cur_mod);
		if (td != NONE) mod = decls.v[td].mod;
	}
	if (td == NONE || decls.v[td].kind != D_TYPE) {
		if (NA(tyname) == NONE && is_builtin_type_name(first)) error_at(NT(tyname), "%s has no constructor functions", str_of(first));
		else error_at(NT(tyname), "unknown type %s%s", str_of(first), did_you_mean(first, NEAR_TYPE, mod));
		check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	if (nn > 1) {
		error_at(NT(tyname), "%s is a variant, it has no constructor functions", str_of(first)); check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	if (mod != cur_mod) visible(td, NT(tyname));
	u32 tmod = decls.v[td].mod;
	u32 fd = module_lookup(tmod, type_fn_name(first, fname));
	if (fd == NONE || decls.v[fd].kind != D_FN) {
		error_at(NT(n), "%s has no function %s in %s%s", str_of(first), str_of(fname),
			mods.v[tmod].name == NONE ? "its module" : mod_shown(tmod), near_type_fn(fname, tmod, first));
		check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	if (!visible(fd, NT(n))) { check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD); }
	TypeId ph[16]; u32 ntp;
	TypeId pat = fn_ret_pattern(fd, ph, &ntp);
	TypeId base = ctor_base(pat);
	if (!is_type_of_decl(base, td)) {
		char c = str_of(first)[0]; if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
		error_at(NT(n), "%s.%s is not a constructor of %s: it returns %s; call it as %c.%s()",
			str_of(first), str_of(fname), str_of(first), type_str(pat), c, str_of(fname));
		check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	/* the type as written: Box[Ship] is concrete, a bare Box is left to inference */
	TypeId written = NONE;
	if (!(decls.v[td].flags & DF_GENERIC)) written = decls.v[td].type;
	else if (nargs) { written = resolve_type_name(tyname, 1); if (TK(written) == TY_BAD) { check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD); } }
	set_type(recv, written != NONE ? written : TYPE_BAD);
	set_type(tyname, written != NONE ? written : decls.v[td].type);   /* the type a use or the prelude gave: the language server reads it */
	if (decls.v[fd].flags & DF_BUILTIN) {
		/* Array[T].with_cap(allocator, n) and friends: the compiler's own constructor, the type as written is the result */
		int bi = (int)decls.v[fd].aux2;
		if (bi != BI_WITH_CAP && bi != BI_WITH_LEN && bi != BI_FROM_PTR && bi != BI_CHAN_MAKE) {
			error_at(NT(n), "%s is not a constructor, call it on a value: x.%s(...)", str_of(fname), str_of(fname));
			check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
		}
		if (bi == BI_WITH_CAP || bi == BI_WITH_LEN) {
			if (written == NONE) {
				error_at(NT(n), "%s.%s needs its type arguments: %s[...].%s(mut allocator, n)", str_of(first), str_of(fname), str_of(first), str_of(fname));
				check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
			}
			node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)bi; in_unsafe = mark;
			return check_builtin(actual, n, bi, exp, fd, written);
		}
		/* from_ptr and Channel's make carry real signatures: checked like a generic fn's, below */
	}
	if (written != NONE && (decls.v[fd].flags & DF_GENERIC)) {
		TypeId seed[16]; for (u32 i = 0; i < 16; i++) seed[i] = NONE;
		unify(base, written, seed);
		memcpy(ctor_seed, seed, sizeof seed); ctor_seeded = 1;
	}
	in_unsafe = mark;
	TypeId rt = (decls.v[fd].flags & DF_BUILTIN) ? finish_builtin_sig_call(actual, n, fd, exp) : finish_user_call(actual, n, fd, exp);
	ctor_seeded = 0;
	if (written == NONE && TK(rt) != TY_BAD) set_type(tyname, ctor_base(rt));   /* a bare Box.of(...): the type inferred */
	if (written != NONE && TK(rt) != TY_BAD && ctor_base(rt) != written)
		error_at(NT(n), "%s.%s returns %s, not %s", str_of(first), str_of(fname), type_str(rt), type_str(written));
	return rt;
}

/* ---- a #builtin fn by its own name, and calls through a *fn value ---- */
/* a #builtin fn is reached as Type.name(...) or x.name(...), never by its own name */
static void builtin_fn_misuse(CallArgs actual, u32 n, u32 d) {
	StrId name = decls.v[d].name;
	int bi = (int)decls.v[d].aux2;
	if (bi == BI_SLICE) error_at(NT(n), "slice is called on a value: x.slice(i, j)");
	else if (bi == BI_WITH_CAP || bi == BI_WITH_LEN)
		error_at(NT(n), "%s is a constructor: write Type.%s(mut allocator, n), as in Array[T].%s(mut allocator, n)",
			str_of(name), str_of(name), str_of(name));
	else
		error_at(NT(n), "%s is a #builtin fn: call it on a value, x.%s(...), or through its module, module::%s(...)",
			str_of(name), str_of(name), str_of(name));
	check_args_loose(actual, 0, 0);
}
/* a #builtin fn named through its module, module::f(...): constructors and slice are called the other way */
static int builtin_by_module_ok(u32 d) {
	int bi = (int)decls.v[d].aux2;
	return bi != BI_WITH_CAP && bi != BI_WITH_LEN && bi != BI_SLICE;
}
/* can x.slice(a, b) take a receiver of this type without a prelude function: a [N]T or a pointer to one */
static int fixed_slice_recv(TypeId t) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	return TK(t) == TY_FIXED;
}

/* argument a for the parameter f of a *fn type, checked as for a call of a function with that parameter:
   &mut and mut marks, own (f.offset) included */
static void check_fnptr_arg(u32 a, TField f) {
	TypeId pt = f.type;
	if (TK(pt) == TY_PTR) { check_ptr_arg(a, pt, "the function", 0); return; }
	if (opt_ptr_arg(a, pt)) { check_ptr_arg(a, types.v[pt].a, "the function", 0); return; }
	if (TK(pt) == TY_SLICE) { check_slice_arg(a, pt, "the function"); return; }
	if (f.offset == 2 && check_mut_copy(a, pt, "the function")) return;
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) { error_at(NT(a), "nothing to mutate"); check_expr(NA(a), NONE); return; }
	if (NK(a) == N_ADDR) { addr_by_value(a, pt, "the function"); return; }
	int marked = NK(a) == N_MARK && NX(a) == MARK_OWN;
	if (f.offset == 1 && !marked && type_is_own(pt) && !is_place(a))
		error_at(NT(a), "the function takes this argument by own, write own %s", NK(a) == N_IDENT ? str_of(NA(a)) : "...");
	else if (marked && !type_is_own(pt) && inst_ctx == NONE && TK(pt) != TY_BAD)
		{ plain_own_said = NT(a); error_at(NT(a), "%s is plain, nothing changes hands: drop the own", type_str(pt)); }
	TypeId vt = check_value(a, pt, type_is_own(pt) ? MV_MOVE : MV_BORROW);
	u32 av = marked ? NA(a) : a;   /* own or mut: the function writes its copy, so a read-only *mut must not reach it */
	if (f.offset && (node_cfl[av] & C_RO) && (types.v[vt].flags & TF_HAS_MUT) && is_place(av))
		error_at(NT(a), "read-only value cannot be passed %s: %s holds a *mut the function could write through",
			f.offset == 1 ? "by own" : "to a mut parameter", type_str(vt));
}

/* f(args) where f is a value of type *fn: the arguments are positional, each checked against its
   parameter as for a call of a function with that signature. marked: the call carries #unsafe */
static TypeId check_fnptr_call(CallArgs actual, u32 n, u32 callee, TypeId exp, int marked) {
	u32 na = actual.n, *args = actual.v;
	in_unsafe = 0;   /* the mark is this call's, not its callee's or its arguments' */
	TypeId ft = check_expr(callee, NONE);
	if (TK(ft) != TY_FNPTR) {
		if (TK(ft) != TY_BAD) error_at(NT(n), "%s cannot be called", type_str(ft));
		for (u32 i = 0; i < na; i++) check_expr(NK(args[i]) == N_NAMED ? NA(args[i]) : args[i], NONE);
		return set_type(n, TYPE_BAD);
	}
	Type t = types.v[ft];
	check_alloc_effect(n, (t.flags & TF_ALLOC) != 0, "function pointer");
	if ((t.flags & TF_UNSAFE) && !marked) error_at(NT(n), "calling a *#unsafe fn requires #unsafe, write #unsafe %s", node_str(n, 1, "f(...)"));
	u32 np = t.count;
	if (NF(n) & F_TARGS) error_at(NT(n), "a call through a pointer takes no type arguments");
	u32 res[64];
	for (u32 i = 0; i < np && i < 64; i++) res[i] = i < na ? args[i] : NONE;
	if (na != np) error_at(NT(n), "the function takes %u argument%s, not %u", np, np == 1 ? "" : "s", na);
	for (u32 i = np; i < na; i++) check_expr(NK(args[i]) == N_NAMED ? NA(args[i]) : args[i], NONE);
	for (u32 i = 0; i < np && i < 64; i++) {
		u32 a = res[i];
		if (a == NONE) continue;
		if (NK(a) == N_NAMED) { error_at(NT(a), "a call through a pointer takes positional arguments only"); check_expr(NA(a), NONE); continue; }
		check_fnptr_arg(a, tfields.v[t.fields + i]);
	}
	u32 rec = extra.n;
	for (u32 i = 0; i < np && i < 64; i++) vpush(extra, res[i]);
	node_aux[n] = rec;
	node_ref[n] = NONE;
	node_cfl[n] |= C_FNCALL;
	return set_type(n, t.b);
}

/* is d a binding or static whose type is *fn, so a call of its name goes through the pointer */
static int fnptr_decl(u32 d) {
	if (d == NONE) return 0;
	Decl *dd = &decls.v[d];
	if (dd->kind == D_LOCAL || dd->kind == D_PARAM) return TK(dd->type) == TY_FNPTR;
	if (dd->kind == D_STATIC) return TK(static_type(d)) == TY_FNPTR;
	return 0;
}

/* would a bare call of name reach a function, were no local in the way? */
static COLD int names_fn(StrId name) {
	u32 d = module_lookup(cur_mod, name);
	if (d != NONE) return decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN;
	for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name) return 1;
	if (prelude_fn(name) != NONE || module_lookup(prelude_string_mod, name) != NONE) return 1;
	return parsed_use && use_lookup(cur_mod, name, NONE) != NONE;
}
/* name(...) where name is a local that is no function: when it hides one, the mistake is the local's name */
static COLD void not_a_function(u32 callee, u32 d) {
	Decl *dd = &decls.v[d];
	const char *name = str_of(dd->name);
	if ((dd->kind != D_LOCAL && dd->kind != D_PARAM) || !names_fn(dd->name)) { error_at(NT(callee), "%s is not a function", name); return; }
	if (dd->flags & DF_HIDES_FN) return;
	dd->flags |= DF_HIDES_FN;
	u32 line, col;
	tok_pos(NT(callee), &line, &col);
	error_at(dd->tok, "%s hides the function %s, which line %u calls: give this %s another name", name, name,
		line, dd->kind == D_PARAM ? "parameter" : "variable");
}

/* a bare call of what a use brings in: as if written qualified */
static COLD TypeId call_used(CallArgs actual, u32 n, u32 callee, u32 d, TypeId exp, int mark) {
	if (decls.v[d].kind == D_STATIC && fnptr_decl((int)d)) return check_fnptr_call(actual, n, callee, exp, mark);
	if (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN) {
		error_at(NT(callee), "%s is not a function", str_of(decls.v[d].name));
		check_args_loose(actual, 0, 0);
		return set_type(n, TYPE_BAD);
	}
	node_ref[callee] = d;
	if (decls.v[d].flags & DF_BUILTIN) {
		if (!builtin_by_module_ok(d)) { builtin_fn_misuse(actual, n, d); return set_type(n, TYPE_BAD); }
		return call_builtin_decl(actual, n, d, exp, mark, 0);
	}
	in_unsafe = mark;
	return finish_user_call(actual, n, d, exp);
}

/* ---- a dot call that finds no function: the hints ---- */

/* x.f(...) where x is ?T or T | E and f exists for T: the receiver is to be unwrapped first. 1 when reported. */
static COLD int dot_call_on_wrapped(CallArgs actual, u32 n, StrId name, TypeId rt) {
	TypeId t = TK(rt) == TY_PTR ? types.v[rt].a : rt;
	if (TK(t) != TY_OPT && TK(t) != TY_RESULT) return 0;
	TypeId inner = types.v[t].a;
	u32 d = lookup_fn_for_dot(name, inner);
	if (d == NONE) {
		/* a pointer parameter takes the payload's address */
		d = lookup_fn_for_dot(name, type_ptr(inner, 0));
		if (d == NONE) return 0;
	}
	/* a #builtin has no Sig */
	u32 sid = decls.v[d].aux;
	TypeId p0 = sid != NONE && sigs.v[sid].np ? sparams.v[sigs.v[sid].pstart].type : NONE;
	error_at(NT(n), "%s takes %s, but %s is %s: unwrap it first, (x orelse ...).%s()", str_of(name), p0 != NONE ? type_str(p0) : type_str(inner),
		arg_text(actual.v[0]), type_str(t), str_of(name));
	check_args_loose(actual, 1, 0);
	return 1;
}

/* text to a number, as other languages spell it: the parse_ function to write instead */
static COLD const char *parse_habit(const char *nm) {
	static const char *ints[] = {"to_int", "to_i", "to_integer", "as_int", "parse", "atoi", "parseInt", "toInt", "stoi", "int_parse", "to_i64"};
	static const char *floats[] = {"to_float", "to_f", "to_double", "to_f64", "atof", "parseFloat", "toFloat", "toDouble", "stof", "stod"};
	for (u32 i = 0; i < sizeof ints / sizeof *ints; i++) if (!strcmp(nm, ints[i])) return "parse_int";
	for (u32 i = 0; i < sizeof floats / sizeof *floats; i++) if (!strcmp(nm, floats[i])) return "parse_float";
	return NULL;
}

/* x.f(...) found nothing: the nearest name and the receiver type */
static COLD void dot_call_missing(CallArgs actual, u32 n, StrId name, TypeId rt) {
	TypeId t = TK(rt) == TY_PTR ? types.v[rt].a : rt;
	const char *nm = str_of(name);
	if (TK(t) == TY_BAD) return;   /* the receiver failed already */
	int k = TK(t);
	if (k == TY_ARRAY || k == TY_SLICE || k == TY_FIXED) {
		static const char *alt[][2] = {{"find", "index_of_where"}, {"any", "contains_where"}, {"count_matches", "count_where"},
			{"sort_by_key", "sort_by"}, {"extend_from_slice", "extend"}, {"append", "extend"}, {"position", "index_of_where"}, {"index", "index_of"}};
		static const char *loop[] = {"map", "filter", "reduce", "fold", "first", "reversed", "all", "for_each", "each"};
		for (u32 i = 0; i < 8; i++) if (!strcmp(nm, alt[i][0])) { error_at(NT(n), "no %s on %s: write xs.%s(...)", nm, type_str(t), alt[i][1]); return; }
		for (u32 i = 0; i < 9; i++) if (!strcmp(nm, loop[i])) { error_at(NT(n), "there is no %s on %s: write a for loop", nm, type_str(t)); return; }
	}
	if (!strcmp(nm, "to_string") && type_is_num(t)) { error_at(NT(n), "number to text: write fmt(mut allocator, value)"); return; }
	if (k == TY_STR || k == TY_STRING) {
		const char *to = parse_habit(nm);
		if (to) { error_at(NT(n), "no %s on %s: write s.%s(), which gives %s", nm, type_str(t), to, to[6] == 'i' ? "?int" : "?f64"); return; }
	}
	if (!strcmp(nm, "unwrap") && (TK(t) == TY_OPT || TK(t) == TY_RESULT)) {
		error_at(NT(n), "there is no unwrap: write value orelse panic(\"...\")"); return;
	}
	if (!strcmp(nm, "value_or") && (TK(t) == TY_OPT || TK(t) == TY_RESULT)) {
		error_at(NT(n), "there is no value_or: write value orelse default_value"); return;
	}
	const char *hint = module_function_hint(name, t, 0);
	/* p.zero() where zero is declared on the type: it makes a value, it does not take one */
	if (!*hint && types.v[t].decl != NONE) {
		u32 tm = decls.v[types.v[t].decl].mod;
		hint = type_fn_hint(name, tm, tm != cur_mod && !is_prelude_mod(tm) ? mods.v[tm].name : NONE);
	}
	error_at(NT(n), "no %s for %s in this module or %s's module%s", nm, type_str(rt), type_str(rt), *hint ? hint : near_dot(name, rt));
}

/* ---- JSON: the default json::from_json and json::to_json of a type ---- */

/* JSON defaults are ordinary checked functions. Only calls that need a default
   create one, cached per concrete type and direction; no runtime type metadata. */
typedef struct { TypeId type; u32 decl; int decode; } JsonDefault;
static VEC(JsonDefault) json_defaults;
static u32 json_mod = NONE;

static u32 json_module(void) {
	if (json_mod != NONE) return json_mod;
	for (u32 m = 0; m < mods.n; m++)
		if (mods.v[m].is_std && mods.v[m].std_name == intern_c("json")) { json_mod = mods.v[m].unit; break; }
	return json_mod;
}

static u32 json_ident(u32 tok, const char *name) {
	return mk_node(N_IDENT, 0, 0, synth_tok(tok, name), intern_c(name), 0);
}
static u32 json_type(u32 tok, TypeId t) { return mk_node(N_TY_RESOLVED, 0, 0, tok, t, 0); }
static u32 json_block(u32 tok, const u32 *stmts, u32 n) {
	u32 rec = extra.n;
	for (u32 i = 0; i < n; i++) vpush(extra, stmts[i]);
	return mk_node(N_BLOCK, 0, 0, tok, rec, n);
}
static u32 json_call(u32 tok, const char *name, const u32 *args, u32 n, TypeId targ) {
	u32 callee = json_ident(tok, name), tn = targ == NONE ? NONE : json_type(tok, targ);
	u32 rec = extra.n;
	vpush(extra, n);
	for (u32 i = 0; i < n; i++) vpush(extra, args[i]);
	if (tn != NONE) { vpush(extra, 1); vpush(extra, tn); }
	u32 call = mk_node(N_CALL, tn == NONE ? 0 : F_TARGS, 0, tok, callee, rec);
	u32 d = module_lookup(json_mod, intern_c(name));
	if (d != NONE) { node_ref[call] = d; node_cfl[call] |= C_DIRECT; }
	return call;
}
/* expr orelse err { return err } */
static u32 json_try(u32 tok, u32 expr) {
	u32 err = json_ident(tok, "err");
	u32 ret = mk_node(N_RETURN, 0, 0, tok, err, 0);
	u32 block = json_block(tok, &ret, 1), rec = extra.n;
	vpush(extra, ORELSE_BLOCK); vpush(extra, NT(err)); vpush(extra, block);
	return mk_node(N_ORELSE, 0, 0, tok, expr, rec);
}
static u32 json_mut(u32 tok, const char *name) {
	return mk_node(N_MARK, 0, MARK_MUT, tok, json_ident(tok, name), 0);
}
static u32 json_mut_writer(u32 tok) { return json_mut(tok, "w"); }
static u32 json_mut_reader(u32 tok) { return json_mut(tok, "r"); }
static u32 json_mut_allocator(u32 tok) { return json_mut(tok, "allocator"); }
static u32 json_int(u32 tok, u64 value) {
	vpush(nums, value);
	return mk_node(N_INT, 0, 0, tok, nums.n - 1, 0);
}
static TypeId json_allocator_type(void) {
	for (u32 d = 0; d < decls.n; d++)
		if (decls.v[d].kind == D_TYPE && std_kind(decls.v[d].mod) == SK_MEM &&
		    !strcmp(str_of(decls.v[d].name), "Allocator"))
			return type_ptr(decls.v[d].type, 1);
	return TYPE_BAD;
}

/* t is an instance of a generic struct that has a hook of its own for this direction, but not one for t. Its author
   chose what the JSON shows, so no default may show the fields */
static int json_hook_misses(TypeId t, int decode) {
	u32 hook = std_hooks[decode ? H_FROM_JSON : H_TO_JSON];
	if (TK(t) != TY_STRUCT || types.v[t].targs == NONE || hook == NONE || hook_group(hook, t) == NONE) return 0;
	u32 d = exact_impl(hook, t);
	TypeId bound[16]; memset(bound, 0xff, sizeof bound);
	return d == NONE || !hook_match(hook_params.v[decls.v[d].aux2], t, bound);
}

/* t is a struct of std, or of a folder module under it, that keeps a field private: its fields are not data, and
   decoding them could build a value its own functions panic on. The structs of std's tests convert like a program's */
static int json_std_private(TypeId t) {
	if (TK(t) != TY_STRUCT || types.v[t].decl == NONE) return 0;
	const char *path = mods.v[toks.v[NT(decls.v[types.v[t].decl].node)].mod].path;
	size_t sl = strlen(std_dir), n = strlen(path);
	if (!sl || strncmp(path, std_dir, sl) || path[sl] != '/' || (n > 9 && !strcmp(path + n - 9, "_test.pmr"))) return 0;
	for (u32 i = 0; i < types.v[t].count; i++)
		if (tfields.v[types.v[t].fields + i].priv) return 1;
	return 0;
}

/* Validate a field through the standard container adapters. Struct fields are
   checked when their own default is requested, so recursive structs terminate.
   A user hook defines its own representation and is checked normally instead. */
static int json_field_ok(TypeId t, int decode) {
	Type ty = types.v[t];
	if (ty.kind == TY_PTR || type_is_own(t) || type_is_nocopy(t) || json_hook_misses(t, decode)) return 0;
	u32 hook = std_hooks[decode ? H_FROM_JSON : H_TO_JSON];
	u32 d = decode ? exact_impl(hook, t) : lookup_impl(hook, t);
	if (d != NONE && decls.v[d].mod != json_module()) return 1;
	/* json's own generic hooks (?T, Array[T]) still need their element checked below; json::Value's does not */
	if (d != NONE && ty.decl != NONE && decls.v[ty.decl].mod == json_module()) return 1;
	if (type_is_num(t) || ty.kind == TY_BOOL || ty.kind == TY_STR || ty.kind == TY_STRING) return 1;
	switch (ty.kind) {
	case TY_STRUCT: return !(ty.flags & (TF_ERROR | TF_VARIANT)) && !json_std_private(t);
	case TY_OPT: case TY_ARRAY: return json_field_ok(ty.a, decode);
	case TY_FIXED: case TY_SLICE: return !decode && json_field_ok(ty.a, decode);
	case TY_MAP: return ty.a == TYPE_STR && json_field_ok(ty.b, decode);
	default: return 0;
	}
}

/* The statements of a struct's default json::from_json: one pass over the members, in the order of the text.
       let mut field0: ?T0 = none                                    one for each field
       expect_object(mut r, mut allocator) orelse err { return err }
       let mut place = 0
       loop {
           set place = next_field(mut r, mut allocator, ["x", "y"], place) orelse err { return err }
           if place == 1 { set field0 = field_value[T0](mut r, mut allocator, "x") orelse err { return err } }
           else if place == 2 { ... }
           else { break }
       }
       return T.with_fields(x = field_or_absent[T0](field0, mut allocator, "x") orelse err { return err }, ...)
   next_field steps over the members that name no field and gives 0 at the closing }. The locals are tokens of
   the compiler's own, so a field's name cannot meet one. */
static void json_decode_body(TypeId t, u32 tok, VecU32 *stmts) {
	u32 nf = types.v[t].count;
	VecU32 parts = {0};
	char slot[32];
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		u32 ft = synth_tok(f.tok, str_of(f.name));
		snprintf(slot, sizeof slot, "field%u", i);
		u32 none = mk_node(N_NONE, 0, 0, ft, 0, 0);
		vpush(*stmts, mk_node(N_LET, F_MUT, 0, synth_tok(ft, slot), none, json_type(ft, type_opt(f.type))));
	}
	u32 enter[] = {json_mut_reader(tok), json_mut_allocator(tok)};
	u32 entered = json_try(tok, json_call(tok, "expect_object", enter, 2, NONE));
	vpush(*stmts, mk_node(N_EXPRSTMT, 0, 0, tok, entered, 0));
	vpush(*stmts, mk_node(N_LET, F_MUT, 0, synth_tok(tok, "place"), json_int(tok, 0), NONE));
	/* the if chain, from the last field back to the first */
	u32 leave = mk_node(N_BREAK, 0, 0, tok, 0, NONE);
	u32 chain = nf ? json_block(tok, &leave, 1) : leave;
	for (u32 i = nf; i-- > 0;) {
		TField f = tfields.v[types.v[t].fields + i];
		u32 ft = synth_tok(f.tok, str_of(f.name));
		snprintf(slot, sizeof slot, "field%u", i);
		u32 args[] = {json_mut_reader(ft), json_mut_allocator(ft), mk_node(N_STR, 0, 0, ft, f.name, 0)};
		u32 value = json_try(ft, json_call(ft, "field_value", args, 3, f.type));
		u32 store = mk_node(N_SET, 0, T_EQ, ft, json_ident(ft, slot), value);
		u32 then = json_block(ft, &store, 1);
		u32 found = mk_node(N_BIN, 0, T_EQEQ, ft, json_ident(ft, "place"), json_int(ft, i + 1));
		u32 rec = extra.n;
		vpush(extra, then); vpush(extra, chain);
		chain = mk_node(N_IF, 0, 0, ft, found, rec);
	}
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		vpush(parts, mk_node(N_STR, 0, 0, synth_tok(f.tok, str_of(f.name)), f.name, 0));
	}
	u32 names = extra.n;
	for (u32 i = 0; i < nf; i++) vpush(extra, parts.v[i]);
	u32 next[] = {json_mut_reader(tok), json_mut_allocator(tok), mk_node(N_ARRAYLIT, 0, 0, tok, names, nf), json_ident(tok, "place")};
	u32 body[] = {
		mk_node(N_SET, 0, T_EQ, tok, json_ident(tok, "place"), json_try(tok, json_call(tok, "next_field", next, 4, NONE))),
		chain,
	};
	vpush(*stmts, mk_node(N_LOOP, 0, 0, tok, json_block(tok, body, 2), NONE));
	parts.n = 0;
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		u32 ft = synth_tok(f.tok, str_of(f.name));
		snprintf(slot, sizeof slot, "field%u", i);
		u32 args[] = {json_ident(ft, slot), json_mut_allocator(ft), mk_node(N_STR, 0, 0, ft, f.name, 0)};
		u32 value = json_try(ft, json_call(ft, "field_or_absent", args, 3, f.type));
		vpush(parts, mk_node(N_NAMED, 0, 0, ft, value, 0));
	}
	u32 ty = mk_node(N_TYPEREF, 0, 0, tok, json_type(tok, t), 0), rec = extra.n;
	vpush(extra, nf);
	for (u32 i = 0; i < nf; i++) vpush(extra, parts.v[i]);
	vpush(*stmts, mk_node(N_RETURN, 0, 0, tok, mk_node(N_CALL, 0, CALL_FIELDS, tok, ty, rec), 0));
	free(parts.v);
}

static u32 json_default(TypeId t, int decode, u32 tok) {
	if (TK(t) != TY_STRUCT || (types.v[t].flags & (TF_OWN | TF_NOCOPY | TF_ERROR | TF_VARIANT)) || json_module() == NONE || json_hook_misses(t, decode)) return NONE;
	const char *verb = decode ? "decode" : "encode", *impl = decode ? "#impl(json::from_json)" : "#impl(json::to_json)";
	if (json_std_private(t)) {
		error_at(tok, "cannot automatically %s %s: it has private fields; define %s for %s", verb, type_str(t), impl, type_str(t));
		return NONE;
	}
	for (u32 i = 0; i < json_defaults.n; i++)
		if (json_defaults.v[i].type == t && json_defaults.v[i].decode == decode) return json_defaults.v[i].decl;
	for (u32 i = 0; i < types.v[t].count; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		if (!json_field_ok(f.type, decode)) {
			error_at(tok, "cannot automatically %s %s.%s: %s has no JSON conversion; define %s for %s", verb,
				type_str(t), str_of(f.name), type_str(f.type), impl, type_str(t));
			return NONE;
		}
	}
	u32 vd = module_lookup(json_mod, intern_c(decode ? "Reader" : "Writer"));
	u32 ed = module_lookup(json_mod, intern_c("JsonError"));
	if (vd == NONE || ed == NONE) return NONE;
	TypeId param = type_ptr(decls.v[vd].type, 1);
	TypeId allocator = decode ? json_allocator_type() : TYPE_BAD;
	if (decode && allocator == TYPE_BAD) return NONE;
	TypeId ret = decode ? type_result(t, decls.v[ed].type) : TYPE_NOTHING;
	u32 first = nodes.n, nf = types.v[t].count;
	VecU32 stmts = {0}, fields = {0};
	if (decode) json_decode_body(t, tok, &stmts);
	else {
		for (u32 i = 0; i < nf; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			u32 ft = synth_tok(f.tok, str_of(f.name));
			u32 key = mk_node(N_STR, 0, 0, ft, f.name, 0);
			u32 value = mk_node(N_FIELDX, 0, 0, ft, json_ident(ft, "x"), 0);
			u32 args[] = {json_mut_writer(ft), key, value};
			u32 call = json_call(ft, "field", args, 3, NONE);
			vpush(fields, mk_node(N_EXPRSTMT, 0, 0, ft, call, 0));
		}
		u32 body = json_block(tok, fields.v, fields.n), rec = extra.n;
		vpush(extra, 0); vpush(extra, body);
		u32 block = mk_node(N_BLOCKEXPR, 0, 0, tok, rec, 0);
		u32 args[] = {json_mut_writer(tok), block};
		u32 call = json_call(tok, "object", args, 2, NONE);
		vpush(stmts, mk_node(N_EXPRSTMT, 0, 0, tok, call, 0));
	}
	u32 body = json_block(tok, stmts.v, stmts.n);
	free(stmts.v); free(fields.v);
	u32 p0 = mk_node(N_PARAM, 0, 0, synth_tok(tok, decode ? "r" : "x"), json_type(tok, decode ? param : t), NONE);
	u32 p1 = mk_node(N_PARAM, 0, 0, synth_tok(tok, decode ? "allocator" : "w"), json_type(tok, decode ? allocator : param), NONE);
	u32 rt = json_type(tok, ret), ps = extra.n;
	vpush(extra, p0); vpush(extra, p1);
	u32 rec = extra.n;
	vpush(extra, ps); vpush(extra, 2); vpush(extra, rt); vpush(extra, body);
	StrId name = decls.v[std_hooks[decode ? H_FROM_JSON : H_TO_JSON]].name;
	u32 node = mk_node(N_FN, 0, 0, synth_tok(tok, str_of(name)), rec, 0);
	u32 mod = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : cur_mod;
	u32 d = new_decl(D_FN, mod, name, node, err_site != NONE ? err_site : tok);
	decls.v[d].flags = DF_INSTANCE;
	node_ref[node] = d;
	sig_from(d, ps, 2, rt, 0);
	JsonDefault entry = {t, d, decode}; vpush(json_defaults, entry);
	push_span(d, first, nodes.n);
	vpush(pending_insts, d);
	return d;
}

/* Select the implementation before checking it as an ordinary function. An
   explicit dispatch type can also seed a generic implementation's result. */
static TypeId dispatch_hook(CallArgs actual, u32 n, u32 hook, TypeId exp) {
	int mark = in_unsafe;
	in_unsafe = 0;
	if (decls.v[hook].aux2 == NONE) return set_type(n, TYPE_BAD);
	HookSignature h = hook_sigs.v[decls.v[hook].aux2];
	u32 rec = NA(decls.v[hook].node), ps = extra.v[rec];
	u32 at = NB(n) + 1 + extra.v[NB(n)];
	TypeId bound[16]; memset(bound, 0xff, sizeof bound);
	const char *mod = mod_shown(decls.v[hook].mod), *name = str_of(decls.v[hook].name);
	int explicit = (NF(n) & F_TARGS) != 0;
	if (explicit) {
		if (!extra.v[at] || extra.v[at] > extra.v[decl_tparams(hook, NULL)]) {
			error_at(NT(n), "wrong number of type arguments for %s::%s", mod, name);
			return set_type(n, TYPE_BAD);
		}
		for (u32 i = 0; i < extra.v[at]; i++) bound[i] = resolve_type(extra.v[at + 1 + i]);
	} else if (!h.return_key && h.count) {
		u32 first = NONE;
		for (u32 i = 0; i < actual.n; i++) {
			u32 a = actual.v[i];
			if ((i == 0 && NK(a) != N_NAMED) || (NK(a) == N_NAMED && TOKSTR(NT(a)) == TOKSTR(NT(extra.v[ps])))) {
				first = a; break;
			}
		}
		if (first != NONE) unify(hook_params.v[h.params], peek_arg(first), bound);
	}
	TypeId t = bound[0];
	if (t == NONE) {
		error_at(NT(n), "cannot determine dispatch type for %s::%s: write %s::%s[T](...)", mod, name, mod, name);
		return set_type(n, TYPE_BAD);
	}
	u32 d = h.return_key ? exact_impl(hook, hook_base(t)) : lookup_impl(hook, t);
	if ((hook == std_hooks[H_TO_JSON] || hook == std_hooks[H_FROM_JSON]) && (d == NONE || json_hook_misses(t, hook == std_hooks[H_FROM_JSON]))) {
		int before = n_errors;
		d = json_default(t, hook == std_hooks[H_FROM_JSON], NT(n));
		if (before != n_errors) return set_type(n, TYPE_BAD);
	}
	if (d == NONE) {
		error_at(NT(n), "%s has no #impl(%s::%s)", type_str(t), mod, name);
		return set_type(n, TYPE_BAD);
	}
	TypeId seed[16]; memset(seed, 0xff, sizeof seed);
	if (explicit && decls.v[d].hook != NONE) {
		for (u32 i = 0; i < extra.v[at]; i++) {
			TypeId pattern = hook_params.v[decls.v[d].aux2 + i];
			if (pattern == NONE || !hook_match(pattern, bound[i], seed)) {
				error_at(NT(n), "type argument %u does not match the implementation of %s::%s", i + 1, mod, name);
				return set_type(n, TYPE_BAD);
			}
		}
	} else if (decls.v[d].flags & DF_GENERIC) unify(hook_params.v[decls.v[d].aux2], t, seed);
	/* Named arguments use the declaration's parameter names at the call site. */
	u32 ips = extra.v[NA(decls.v[d].node)];
	for (u32 i = 0; i < actual.n; i++) if (NK(actual.v[i]) == N_NAMED) {
		u32 a = actual.v[i], j = 0;
		while (j < h.count && TOKSTR(NT(extra.v[ps + j])) != TOKSTR(NT(a))) j++;
		if (j < h.count) actual.v[i] = mk_node(N_NAMED, 0, 0, NT(extra.v[ips + j]), NA(a), 0);
		else error_at(NT(a), "unknown parameter %s of %s::%s", str_of(TOKSTR(NT(a))), mod, name);
	}
	NF(n) &= ~F_TARGS;
	if (decls.v[d].flags & DF_GENERIC) { memcpy(ctor_seed, seed, sizeof seed); ctor_seeded = 1; }
	in_unsafe = mark;
	TypeId ret = finish_user_call(actual, n, d, exp);
	if (explicit) NF(n) |= F_TARGS;
	return ret;
}

/* ---- check_call ---- */

static TypeId check_call_in(CallArgs actual, u32 n, TypeId exp);
static TypeId check_call(u32 n, TypeId exp) {
	u32 rec = NB(n), count = extra.v[rec], small[8];
	int dot = NK(n) == N_DOTCALL;
	int receiver = dot && (NK(NA(n)) != N_TYPEREF || (node_cfl[n] & C_USERIDX));
	TmpMark mark = tmp_mark();
	CallArgs actual = {small, count + receiver};
	if (actual.n > sizeof small / sizeof *small) actual.v = tmp_take(actual.n);
	if (receiver) actual.v[0] = NA(n);
	memcpy(actual.v + receiver, extra.v + rec + 1, count * sizeof *actual.v);
	u32 saved_recv = dot_recv;
	if (dot) dot_recv = NA(n);
	TypeId t = check_call_in(actual, n, exp);
	dot_recv = saved_recv;
	tmp_release(mark);
	return t;
}
static TypeId check_call_in(CallArgs actual, u32 n, TypeId exp) {
	int mark = in_unsafe;   /* handed on to the callee at the end, nested calls must not see it */
	in_unsafe = 0;
	/* Type.f(args) is a constructor call; a call the checker made itself (x.core::fmt() on a variant value) is not */
	if (NK(n) == N_DOTCALL && NK(NA(n)) == N_TYPEREF && !(node_cfl[n] & C_USERIDX)) return check_type_call(actual, n, exp, mark);
	if (NK(n) == N_DOTCALL) {
		StrId name = TOKSTR(NT(n));
		u32 recv = NA(n);
		TypeId rt = recv_type_peek(recv);
		/* obj.cb(x): a field that holds a *fn is called through it */
		TypeId rt0 = TK(rt) == TY_PTR ? types.v[rt].a : rt;
		if (TK(rt0) == TY_STRUCT) {
			TypeId fty = tfield_type(rt0, name, NULL, NULL);
			if (fty != NONE && TK(fty) == TY_FNPTR) {
				u32 fld = mk_node(N_FIELDX, 0, 0, NT(n), recv, 0);
				NK(n) = N_CALL; NA(n) = fld;
				actual.v++; actual.n--;   /* the field is the callee */
				return check_fnptr_call(actual, n, fld, exp, mark);
			}
		}
		u32 d = lookup_for_call(n, name, rt);
		if (d != NONE) {
			in_unsafe = mark;
			if (decls.v[d].flags & DF_BUILTIN) return call_builtin_decl(actual, n, d, exp, mark, 1);
			return finish_user_call(actual, n, d, exp);
		}
		if (dot_call_on_wrapped(actual, n, name, rt)) return set_type(n, TYPE_BAD);
		if (!strcmp(str_of(name), "null")) { error_at(NT(n), "there is no null: write none for an optional"); return set_type(n, TYPE_BAD); }
	for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) {
			if (b == BI_SLICE && !fixed_slice_recv(rt)) break;   /* slice belongs to Array, Str and String, and a fixed array */
			u32 sd = sig_builtin_decl(b);
			if (sd != NONE) return call_builtin_decl(actual, n, sd, exp, mark, 1);
			node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b; in_unsafe = mark; return check_builtin(actual, n, b, exp, NONE, NONE);
		}

		dot_call_missing(actual, n, name, rt);
		check_args_loose(actual, 1, 0);
		return set_type(n, TYPE_BAD);
	}
	u32 callee = NA(n);
	if (node_cfl[n] & C_DIRECT) {
		u32 d = node_ref[n];
		if (decls.v[d].flags & DF_BUILTIN) return call_builtin_decl(actual, n, d, exp, mark, 0);
		in_unsafe = mark;
		return finish_user_call(actual, n, d, exp);
	}
	if (NX(n) == CALL_ISTR) {
		int bare = text_node != n;
		if (bare) error_at(NT(n), "this String needs a buffer: write fmt(mut allocator, \"...\")");
		node_cfl[n] |= C_BUILTIN; node_ref[n] = BI_PRINT; in_unsafe = mark;
		check_builtin(actual, n, BI_PRINT, NONE, NONE, NONE); return set_type(n, bare ? TYPE_BAD : TYPE_TEXT);
	}   /* "a ${x}" */
	if (NK(callee) == N_TYPEREF) return check_constructor(actual, n, callee, exp, mark);
	/* Bare calls try locals, this module, then string's free functions. Array helpers for
	   equal and index_of precede builtins, then come plain prelude functions and finally use.
	   A shared name can let the first argument decide at each step. */
	if (NK(callee) == N_IDENT) {
		StrId name = NA(callee);
		u32 d = lookup_local(name);
		if (d != NONE && TK(decls.v[d].type) == TY_BLOCK) {
			/* calling a #block parameter */
			if (NF(n) & F_TARGS) error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(name));
			TypeId bt = decls.v[d].type;
			node_ref[n] = d; node_cfl[n] |= C_BLOCKCALL; node_ref[callee] = d;
			decls.v[d].flags |= DF_READ;
			paste_site(NONE);
			if (actual.n != types.v[bt].count) error_at(NT(n), "%s takes %u arguments", str_of(name), types.v[bt].count);
			u32 rec = extra.n;
			for (u32 i = 0; i < types.v[bt].count; i++) vpush(extra, i < actual.n ? actual.v[i] : NONE);
			for (u32 i = 0; i < types.v[bt].count && i < actual.n; i++) {
				TField f = tfields.v[types.v[bt].fields + i];
				u32 a = actual.v[i];
				if (TK(f.type) == TY_PTR) check_ptr_arg(a, f.type, str_of(name), 0);
				else if (TK(f.type) == TY_SLICE) check_slice_arg(a, f.type, str_of(name));
				else check_value(a, f.type, type_is_own(f.type) ? MV_MOVE : MV_BORROW);
			}
			node_aux[n] = rec;
			return set_type(n, types.v[bt].b);
		}
		if (d == NONE) {
			d = module_lookup(cur_mod, name);
			if (d != NONE && actual.n && decls.v[d].kind == D_FN && !(decls.v[d].flags & DF_BUILTIN) && !is_hook_decl(d) && !is_prelude_mod(cur_mod))
				d = prelude_or_own(actual.v[0], name, d, NT(callee));
			if (d == DECL_REPORTED) goto reported;
		}
		if (d == NONE && (d = module_lookup(prelude_string_mod, name)) != NONE) {   /* the prelude string module's free functions */
			if (decls.v[d].flags & DF_BUILTIN) d = NONE;
			else if (actual.n) {
				/* a name another prelude module declares too, free(xs, ...): the first argument picks, as the dot form does */
				d = prelude_by_arg(actual.v[0], name, d);
				if (decls.v[d].flags & DF_BUILTIN) { node_ref[callee] = d; in_unsafe = mark; return call_builtin_decl(actual, n, d, exp, mark, 0); }
			}
		}
		if (d != NONE && UNLIKELY(decls.v[d].shared)) {
			d = shared_call_pick(actual, d, NT(callee));
			if (d == DECL_REPORTED) goto reported;
		}
		if (fnptr_decl(d)) return check_fnptr_call(actual, n, callee, exp, mark);
		if (d != NONE && (decls.v[d].flags & DF_BUILTIN) && toks.v[decls.v[d].tok].mod == cur_mod) d = NONE;   /* std/array calling its own push: the builtin */
		if (d != NONE) {
			Decl *dd = &decls.v[d];
			if (dd->kind == D_FN && (dd->flags & DF_BUILTIN)) { builtin_fn_misuse(actual, n, d); return set_type(n, TYPE_BAD); }
			if (dd->kind == D_FN || dd->kind == D_EXTERN) { node_ref[callee] = d; in_unsafe = mark; return finish_user_call(actual, n, d, exp); }
			if (!import_clash(d)) not_a_function(callee, d);
			check_args_loose(actual, 0, 0);
			return set_type(n, TYPE_BAD);
		}
		/* equal, index_of and len name both a builtin and an array module helper. A bare call picks by its
		   first argument, just as the dot form does, before the builtin fallback claims the name. */
		if (actual.n && (name == bi_ids[BI_EQUAL] || name == bi_ids[BI_INDEX_OF] || name == S_len)) {
			u32 first = actual.v[0];
			TypeId t = recv_type_peek(NK(first) == N_NAMED ? NA(first) : first);
			if (TK(t) == TY_PTR) t = types.v[t].a;
			int k = TK(t);
			if (name == S_len ? unchecked_slice_inner(t) != NONE : k == TY_ARRAY || k == TY_SLICE || k == TY_FIXED) {
				d = method_candidate(prelude_array_mod, name, t, NONE);
				if (d != NONE && !(decls.v[d].flags & DF_BUILTIN)) {
					if (parsed_use) d = prelude_or_use(actual.v[0], name, d);
					node_ref[callee] = d; in_unsafe = mark; return finish_user_call(actual, n, d, exp);
				}
			}
		}
		for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT && b != BI_SLICE) {
			if ((d = sig_builtin_decl(b)) != NONE) { node_ref[callee] = d; return call_builtin_decl(actual, n, d, exp, mark, 0); }
			node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b; in_unsafe = mark;
			TypeId r = check_builtin(actual, n, b, exp, NONE, NONE);
			lint_builtin_call(n, b, actual.v, actual.n);
			return r;
		}
		d = prelude_fn(name);
		/* The prelude's UncheckedSlice accessors only apply to their own receiver. In particular
		   at(&array, i) and at_mut(&mut array, i) remain unknown functions. */
		if (d != NONE && actual.n && unchecked_slice_accessor(&decls.v[d])) {
			u32 first = actual.v[0];
			TypeId t = recv_type_peek(NK(first) == N_NAMED ? NA(first) : first);
			if (TK(t) == TY_PTR) t = types.v[t].a;
			if (unchecked_slice_inner(t) == NONE) d = NONE;
		}
		if (d != NONE) {
			if (actual.n) d = prelude_by_arg(actual.v[0], name, d);
			if (parsed_use && actual.n) d = prelude_or_use(actual.v[0], name, d);
			if (UNLIKELY(decls.v[d].shared)) {
				d = shared_call_pick(actual, d, NT(callee));
				if (d == DECL_REPORTED) goto reported;
			}
			node_ref[callee] = d; in_unsafe = mark;
			if (decls.v[d].flags & DF_BUILTIN) return call_builtin_decl(actual, n, d, exp, mark, 0);   /* free(m, ...) on a Map */
			return finish_user_call(actual, n, d, exp);
		}
		if (parsed_use && (d = use_lookup(cur_mod, name, NT(callee))) != NONE) {
			/* a used module's shared name, dot(a, b) for Vec2 and Vec3: the first argument picks */
			if (decls.v[d].shared) {
				d = shared_call_pick(actual, d, NT(callee));
				if (d == DECL_REPORTED) goto reported;
			}
			return call_used(actual, n, callee, d, exp, mark);
		}
		if (!strcmp(str_of(name), "with_cap") || !strcmp(str_of(name), "with_len"))
			error_at(NT(callee), "%s is a constructor: write Type.%s(mut allocator, n), as in Array[T].%s(mut allocator, n)",
				str_of(name), str_of(name), str_of(name));
		else if (!strcmp(str_of(name), "str")) error_at(NT(callee), "number to text: write fmt(mut allocator, value)");
		else if (!strcmp(str_of(name), "ok") || !strcmp(str_of(name), "error")) {
			/* other languages wrap: here a value and an error convert by themselves, and Nothing | E succeeds by a bare return */
			u32 argc = NB(n) != NONE ? extra.v[NB(n)] : 0;
			if (!argc) error_at(NT(callee), "there is no %s(): a function that only fails returns Nothing | E; write a bare return or reach the end", str_of(name));
			else error_at(NT(callee), "there is no %s(...): %s converts by itself, write %s", str_of(name),
				str_of(name)[0] == 'o' ? "a value" : "an error", arg_text(extra.v[NB(n) + 1]));
		}
		else {
			/* a function moved onto a type, parse(...) for fn Config.parse, wins over the other languages' parse habit;
			   so does an imported module's parse, but not one in a std module nobody imported, flag::parse */
			const char *habit = parse_habit(str_of(name));
			const char *hint = type_fn_hint(name, cur_mod, NONE);
			if (!*hint) hint = imported_type_fn_hint(name);
			if (!*hint) hint = module_function_hint(name, NONE, habit != NULL);
			if (!*hint && habit)   /* no code, as for s.to_int(): the message is the fix, a language server adds no import of its own */
				error_at(NT(callee), "unknown function %s: write s.%s(), which gives %s", str_of(name), habit, habit[6] == 'i' ? "?int" : "?f64");
			else error_code_at(NT(callee), DCODE_UNKNOWN_NAME, name, "unknown function %s%s", str_of(name), *hint ? hint : did_you_mean(name, NEAR_FN, cur_mod));
		}
		check_args_loose(actual, 0, 0);
		return set_type(n, TYPE_BAD);
	}
	if (NK(callee) == N_QUAL && NA(callee) == bi_mem_ns && prelude_mem_mod == NONE && module_lookup(cur_mod, NA(callee)) == NONE) {
		/* the builtin namespace mem::, no import needed; an imported module named mem wins */
		int mb = mem_builtin(NB(callee));
		if (!mb) {
			error_at(NT(callee), "mem has no function %s", str_of(NB(callee)));
			check_args_loose(actual, 0, 0);
			return set_type(n, TYPE_BAD);
		}
		node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)mb; in_unsafe = mark;
		return check_builtin(actual, n, mb, exp, NONE, NONE);
	}
	if (NK(callee) == N_QUAL) {
		u32 m = lookup_import(cur_mod, NA(callee), NT(callee));
		if (m == NONE) return set_type(n, TYPE_BAD);
		u32 d = module_lookup(m, NB(callee));
		if (d != NONE && decls.v[d].kind == D_STATIC && fnptr_decl(d)) { visible(d, NT(callee)); return check_fnptr_call(actual, n, callee, exp, mark); }
		if (d == NONE || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN)) {
			const char *hint = type_fn_hint(NB(callee), m, NA(callee));
			error_at(NT(callee), "%s has no function %s%s", str_of(NA(callee)), str_of(NB(callee)), *hint ? hint : did_you_mean(NB(callee), NEAR_FN, m));
			return set_type(n, TYPE_BAD);
		}
		if (UNLIKELY(decls.v[d].shared)) {
			d = shared_call_pick(actual, d, NT(callee));
			if (d == DECL_REPORTED) goto reported;
		} else
		visible(d, NT(callee));
		if (decls.v[d].flags & DF_BUILTIN) {
			if (!builtin_by_module_ok(d)) { builtin_fn_misuse(actual, n, d); return set_type(n, TYPE_BAD); }
			node_ref[callee] = d;
			return call_builtin_decl(actual, n, d, exp, mark, 0);
		}
		node_ref[callee] = d;
		in_unsafe = mark;
		return finish_user_call(actual, n, d, exp);
	}
	/* any other expression: a call, a field, an element or a deref holding a *fn */
	return check_fnptr_call(actual, n, callee, exp, mark);

reported:
	/* Lookup diagnosed the callee. Check arguments without a signature or the call's #unsafe. */
	check_args_loose(actual, 0, 0);
	return set_type(n, TYPE_BAD);
}

/* ---- constructors ---- */

/* fn Point(x: int, y: int) -> Point, declared beside type td: its constructor, or NONE */
static u32 ctor_fn(u32 td) {
	u32 fd = module_lookup(decls.v[td].mod, type_fn_name(decls.v[td].name, decls.v[td].name));
	return fd != NONE && decls.v[fd].kind == D_FN ? fd : NONE;
}

static TypeId check_constructor(CallArgs actual, u32 n, u32 tyref, TypeId exp, int mark) {
	u32 gd = generic_type_decl(NA(tyref));
	TypeId t = NONE;
	/* Point(...) calls the type's constructor, fn Point(...), when the module declares one, and builds the struct
	   from its fields when it does not; Point.with_fields(...) always builds it, which is what fn Point's body writes */
	int positional = 0;
	for (u32 i = 0; i < actual.n; i++) if (NK(actual.v[i]) != N_NAMED) positional = 1;
	int fields = NX(n) == CALL_FIELDS;   /* Point.with_fields(...): never the constructor */
	u32 ctd = gd;
	if (gd == NONE) {
		t = NK(NA(tyref)) == N_TY_RESOLVED ? NA(NA(tyref)) : resolve_type_name(NA(tyref), 1);
		if (TK(t) == TY_STRUCT && !(types.v[t].flags & TF_VARIANT)) ctd = types.v[t].decl;
	}
	int no_ctor = 0;
	if (ctd != NONE && !fields) {
		u32 fd = ctor_fn(ctd);
		if (fd != NONE) {
			if (!visible(fd, NT(n))) { check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD); }
			/* Pair[f32, int](1.5, 2): the written type arguments bind the type parameters */
			TypeId written = gd == NONE && t != NONE && TK(t) != TY_BAD ? t : NONE;
			TypeId known = written != NONE ? written : exp;
			if ((decls.v[fd].flags & DF_GENERIC) && known != NONE && (written != NONE || is_type_of_decl(exp, ctd))) {
				/* let p: Pair[f32, int] = Pair(1.5, 2): the expected type binds the type parameters first */
				TypeId ph[16]; u32 ntp;
				TypeId base = ctor_base(fn_ret_pattern(fd, ph, &ntp));
				TypeId seed[16]; for (u32 i = 0; i < 16; i++) seed[i] = NONE;
				unify(base, known, seed);
				memcpy(ctor_seed, seed, sizeof seed); ctor_seeded = 1;
			}
			if (cur_fn != NONE && decls.v[cur_fn].node == decls.v[fd].node && actual.n && !positional) {
				const char *tn = str_of(decls.v[ctd].name);
				error_at(NT(n), "%s(...) inside fn %s calls fn %s again: %s.with_fields(...) builds the value from its fields", tn, tn, tn, tn);
				check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
			}
			in_unsafe = mark;
			ctor_fields_of = gd == NONE ? t : decls.v[ctd].type;
			TypeId rt = finish_user_call(actual, n, fd, exp);
			ctor_fields_of = NONE;
			ctor_seeded = 0;
			set_type(tyref, TK(rt) == TY_BAD ? rt : ctor_base(rt));
			return rt;
		}
		no_ctor = positional;
	}
	if (gd != NONE) t = infer_constructor(NA(tyref), gd, actual.v, actual.n, exp);
	set_type(tyref, t);
	Type *ty = &types.v[t];
	if (ty->kind == TY_BAD) { check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD); }
	if (ty->kind == TY_STRING) {
		error_at(NT(n), "to format a value as text, write fmt(mut allocator, value); an empty String buffer is made with String.with_cap(mut allocator, n)");
		check_args_loose(actual, 0, 0); return set_type(n, TYPE_BAD);
	}
	if (type_payloadless(t) && actual.n == 1 && NK(actual.v[0]) != N_NAMED) {
		/* Color(n): the variant whose tag is n, checked like u8(x); the call becomes that conversion */
		u32 a = actual.v[0];
		TypeId at = check_value(a, TYPE_INT, MV_BORROW);
		if (!type_is_int(at) && TK(at) != TY_BAD) error_at(NT(a), "%s(n) takes the tag number, an integer, not %s", type_str(t), type_str(at));
		type_layout(t, NT(n));
		u32 tn = mk_node(N_TY_RESOLVED, 0, 0, NT(n), t, 0);
		NK(n) = N_CAST; NX(n) = CAST_VARIANT; nodes.v[n].a = tn; nodes.v[n].b = a;
		return set_type(n, t);
	}
	if (ty->kind != TY_STRUCT && ty->kind != TY_STR && ty->kind != TY_ARRAY && ty->kind != TY_MAP) {
		error_at(NT(n), "%s cannot be constructed this way", type_str(t)); return set_type(n, TYPE_BAD);
	}
	type_layout(t, NT(n));
	type_seed_fields(t);   /* an Array or Map has its private fields only once seeded: without them the literal passes with none */
	u32 nf = types.v[t].count;
	if (types.v[t].decl != NONE && decls.v[types.v[t].decl].mod != cur_mod) {
		/* from another module a literal needs every field pub */
		char names[256]; size_t l = 0; names[0] = 0;
		for (u32 i = 0; i < nf; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (f.priv && l < sizeof names - 64) buf_addf(names, sizeof names, &l, "%s%s", l ? ", " : "", str_of(f.name));
		}
		if (l) {
			if (ty->kind == TY_ARRAY) error_at(NT(n), "%s has private fields (%s): an empty one is [], one with room is %s.with_cap(mut allocator, n)", type_str(t), names, type_str(t));
			else if (ty->kind == TY_MAP) error_at(NT(n), "%s has private fields (%s): make one with %s.with_cap(mut allocator, n)", type_str(t), names, type_str(t));
			else error_at(NT(n), "%s has private fields (%s), build it with a function from its module", type_str(t), names);
			for (u32 i = 0; i < actual.n; i++) {
				u32 a = actual.v[i];
				check_expr(NK(a) == N_NAMED ? NA(a) : a, NONE);
			}
			return set_type(n, TYPE_BAD);
		}
	}
	u32 res_small[64], *res = nf <= 64 ? res_small : xrealloc(NULL, nf * sizeof *res);   /* any number of fields */
	for (u32 i = 0; i < nf; i++) res[i] = NONE;
	int single = (types.v[t].flags & TF_VARIANT) && nf == 1 && tfields.v[types.v[t].fields].name == S_value;
	int bad_name = 0;   /* a misnamed field is the one then missing: one error */
	for (u32 i = 0; i < actual.n; i++) {
		u32 a = actual.v[i];
		if (NK(a) != N_NAMED) {
			if (single && i == 0) { res[0] = a; continue; }
			if (no_ctor == 1) {
				const char *tn = str_of(decls.v[ctd].name);
				error_at(NT(a), "a %s literal names every field: %s(field = value); for %s(a, b) its module declares a constructor, fn %s(...) -> %s",
					type_str(t), type_str(t), tn, tn, tn);
				no_ctor = 2;
			} else if (!no_ctor) error_at(NT(a), "a %s literal names every field: %s(field = value)", type_str(t), type_str(t));
			continue;
		}
		int idx = -1; tfield_type(t, TOKSTR(NT(a)), NULL, &idx);
		if (idx < 0) { error_at(NT(a), "%s has no field %s%s", type_str(t), str_of(TOKSTR(NT(a))), near_field(t, TOKSTR(NT(a)))); bad_name = 1; continue; }
		if (res[idx] != NONE) { error_at(NT(a), "field %s given twice", str_of(TOKSTR(NT(a)))); continue; }
		res[idx] = NA(a);
	}
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		if (res[i] == NONE) { if (!bad_name) error_at(NT(n), "%s literal is missing %s", type_str(t), str_of(f.name)); continue; }
		TypeId vt = check_value(res[i], f.type, type_is_own(f.type) ? MV_MOVE : MV_BORROW);
		check_launder(res[i], vt, NT(res[i]));
	}
	u32 rec = extra.n;
	for (u32 i = 0; i < nf; i++) vpush(extra, res[i]);
	if (res != res_small) free(res);
	node_aux[n] = rec;
	node_ref[n] = NONE;
	return set_type(n, t);
}
