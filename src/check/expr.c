/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Expressions, continued: branches, literals, operators, and check_expr itself
 * ====================================================================== */

/* ---- joins ---- */
typedef struct { Snap s; int has; const char *name; } Acc;
static void acc_add(Acc *a, u32 limit, u32 tok, const char *name) {
	if (!reach) return;
	if (!a->has) { a->s = snap_take(); a->has = 1; a->name = name; return; }
	for (u32 p = 0; p < limit && p < a->s.n; p++) if (snap_bit(&a->s, p) != bit(p)) {
		int ca = snap_bit(&a->s, p);
		error_at(tok, "%s consumed in %s but not in %s", path_name(p), ca ? a->name : name, ca ? name : a->name);
		break;
	}
}
static void acc_finish(Acc *a) {
	if (a->has) { snap_restore(a->s); reach = 1; snap_free(&a->s); }
	else reach = 0;
}

static int unify_compare;   /* the unifier serves a comparison: its message says so */
static TypeId unify_branches(u32 a, TypeId ta, u32 b, TypeId tb, u32 tok) {
	if (ta == tb) return ta;
	if (TK(ta) == TY_NEVER) return tb;
	if (TK(tb) == TY_NEVER) return ta;
	if (TK(ta) == TY_BAD || TK(tb) == TY_BAD) return TYPE_BAD;
	if (type_is_num(ta) && type_is_num(tb)) return arith_unify(a, ta, b, tb, tok);
	if (decay(ta) == decay(tb) && (ta != decay(ta) || tb != decay(tb))) {
		TypeId u = decay(ta);
		if (ta != u) coerce(a, ta, u, tok);
		if (tb != u) coerce(b, tb, u, tok);
		return u;
	}
	if (convertible(tb, ta)) { coerce(b, tb, ta, tok); return ta; }
	if (convertible(ta, tb)) { coerce(a, ta, tb, tok); return tb; }
	const char *sa, *sb;
	type_str_pair(ta, tb, &sa, &sb);
	if (unify_compare) error_at(tok, "cannot compare %s with %s", sa, sb);
	else error_at(tok, "the branches have different types, %s and %s", sa, sb);
	return TYPE_BAD;
}

/* ---- if: its arms as statements or as a value ---- */

/* no if, if as or if let: as the arm of a value each is a value, and check_branch tells the two apart */
static int is_stmt_kind(u32 n) {
	switch (NK(n)) { case N_RETURN: case N_BREAK: case N_CONTINUE: case N_SET: case N_LET: case N_LOOP: case N_WHILE: case N_FOR: return 1; }
	return 0;
}

/* an if with an else, or a match, that ends a value block: it is the block's value, as if in parentheses */
static int tail_is_value(u32 s) {
	switch (NK(s)) {
	case N_MATCH: return 1;
	case N_IF: return NB(s) != NONE && extra.v[NB(s) + 1] != NONE;
	case N_IFAS: return extra.v[NB(s) + 2] != NONE;
	case N_IFLET: return extra.v[NA(s) + 2] != NONE;
	}
	return 0;
}

static TypeId check_branch(u32 b, TypeId exp, int as_value) {
	if (NK(b) == N_BLOCK) return as_value ? check_block_value(b, exp) : check_block(b);
	if (is_stmt_kind(b)) { check_stmt(b); return reach ? TYPE_NOTHING : TYPE_NEVER; }
	if (as_value) return check_value(b, exp, MV_MOVE);
	if (NK(b) == N_IF) { check_if(b, NONE, 0); node_cfl[b] |= C_CHECKED; return reach ? TYPE_NOTHING : TYPE_NEVER; }
	if (NK(b) == N_MATCH) { check_match(b, NONE, 0); node_cfl[b] |= C_CHECKED; return reach ? TYPE_NOTHING : TYPE_NEVER; }
	if (NK(b) == N_IFAS) { check_ifas(b); return reach ? TYPE_NOTHING : TYPE_NEVER; }
	if (NK(b) == N_IFLET) { check_stmt(b); return reach ? TYPE_NOTHING : TYPE_NEVER; }
	TypeId t = check_expr(b, NONE);
	if (reach && !is_place(b) && NK(b) != N_MARK && NK(b) != N_IF && NK(b) != N_MATCH) {
		if (type_is_own(t)) error_at(NT(b), "result not consumed");
		else if (must_handle(t)) error_at(NT(b), "%s", result_dropped(t));
	}
	return reach ? TYPE_NOTHING : TYPE_NEVER;
}

/* a branch value that is an untyped constant, or an if/match all of whose branches are: it
   takes the type of a typed sibling branch (see check_if, check_match) */
static int is_untyped(u32 b) {
	switch (NK(b)) {
	case N_BLOCK: {
		if (NB(b) != 1) return 0;
		u32 s = extra.v[NA(b)];
		if (tail_is_value(s)) return is_untyped(s);
		return NK(s) == N_EXPRSTMT && is_untyped(NA(s));
	}
	case N_IF: {
		u32 t = extra.v[NB(b)], e = extra.v[NB(b) + 1];
		return e != NONE && is_untyped(t) && is_untyped(e);
	}
	case N_IFAS: case N_IFLET: {
		u32 rec = NK(b) == N_IFAS ? NB(b) : NA(b);
		u32 t = extra.v[rec + 1], e = extra.v[rec + 2];
		return e != NONE && is_untyped(t) && is_untyped(e);
	}
	case N_MATCH: {
		u32 rec = NB(b), narms = extra.v[rec + 1];
		if (!narms) return 0;
		for (u32 i = 0; i < narms; i++) if (!is_untyped(NA(extra.v[rec + 2 + i]))) return 0;
		return 1;
	}
	}
	return is_lit(b);
}

/* the type asked of an arm: an untyped constant checked after a typed number arm takes its type, so
   if let v = o { v } else { 7 } on a ?i32 is an i32. other_t is NONE while the other arm is unchecked */
static TypeId arm_hint(int free_ty, u32 arm, u32 other, TypeId other_t, TypeId exp) {
	return free_ty && other_t != NONE && type_is_num(other_t) && is_untyped(arm) && !is_untyped(other) ? other_t : exp;
}

/* an if-arm a build constant rules out: the nodes checking it makes are dead too */
static COLD TypeId check_dead_arm(u32 arm, TypeId exp, int as_value) {
	u32 lo = nodes.n, s0 = fn_spans.n;
	TypeId t = check_branch(arm, exp, as_value);
	/* a function the arm made (a generic's instance, a global's initializer) is cached: a live call reuses it,
	   so its nodes stay out of the dead runs */
	for (u32 k = lo; k < nodes.n; ) {
		u32 end = nodes.n, skip = k;
		for (u32 i = s0; i < fn_spans.n; i++) {
			NodeSpan *sp = &fn_spans.v[i];
			if (sp->lo <= k && k < sp->hi && sp->hi > skip) skip = sp->hi;
			else if (sp->lo > k && sp->lo < end) end = sp->lo;
		}
		if (skip > k) { k = skip; continue; }
		vpush(dead_nodes, k); vpush(dead_nodes, end);
		k = end;
	}
	return t;
}
#define check_arm(arm, dead, exp, as_value) ((arm) == (dead) ? check_dead_arm(arm, exp, as_value) : check_branch(arm, exp, as_value))

/* An if on a build constant: gen makes only the live arm, and the dead arm's parsed nodes reach no function.
   The parser makes a node after its children, cond then then then else, so they are one run. Returns the
   dead arm, or NONE. */
static COLD u32 fold_if(u32 n) {
	u32 c = NA(n), then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	int k = NK(c);
	if (!(k == N_QUAL || k == N_BOOL || (k == N_UN && NX(c) == T_NOT) || (k == N_BIN && (NX(c) == T_AND || NX(c) == T_OR)) ||
		(k == N_IDENT && node_ref[c] < decls.n && decls.v[node_ref[c]].kind == D_STATIC) ||
		(k == N_CALL && node_ref[c] == BI_BUILD_FLAG && (node_cfl[c] & C_BUILTIN)))) return NONE;
	int fold = const_bool(cur_mod, c, 0);
	if (fold < 0) return NONE;
	node_cfl[n] |= fold ? C_IF_THEN : C_IF_ELSE;
	u32 dead = fold ? els : then;
	if (dead != NONE) { vpush(dead_nodes, fold ? then + 1 : NA(n) + 1); vpush(dead_nodes, dead + 1); }
	return dead;
}

/* An if statement written with then is a guard: each arm returns, breaks, continues or calls what never returns.
   An arm that does anything else belongs in a block, or the if in a value. A block arm, and an else that is
   the next if of a chain, are not checked here. Called right after the arm is checked, while reach says whether it ends. */
static u32 fn_tail_if = NONE;   /* the if that ends a function returning a value: its missing return says to return it */
static u32 else_of(u32 n) {
	if (NK(n) == N_IF) return extra.v[NB(n) + 1];
	if (NK(n) == N_IFAS) return extra.v[NB(n) + 2];
	if (NK(n) == N_IFLET) return extra.v[NA(n) + 2];
	return NONE;
}
static int ends_function(u32 n) {
	for (u32 x = fn_tail_if; x != NONE; x = else_of(x)) if (x == n) return 1;
	return 0;
}
static void arm_leaves(u32 n, u32 arm, u32 els, int as_value) {
	if (!(NF(n) & F_THENFORM) || as_value || !reach || arm == NONE) return;
	int k = NK(arm);
	if (k == N_BLOCK || k == N_IF || k == N_IFAS || k == N_IFLET) return;
	if (els != NONE && ends_function(n)) return;
	if (els == NONE) error_at(NT(arm), "then with no else is for leaving: return, break, continue or panic; anything else goes in a block, if ... { ... }");
	else error_at(NT(arm), "an if statement with then and else is for leaving too: for a value write set x = if c then a else b; anything else goes in blocks, if ... { ... } else { ... }");
}

static TypeId check_if(u32 n, TypeId exp, int as_value) {
	lint_if_chain(n);
	check_value(NA(n), TYPE_BOOL, MV_BORROW);
	u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	u32 dead = have_build ? fold_if(n) : NONE;   /* on a build constant both arms are still checked */
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {0};
	/* with no type asked for, an untyped constant branch is checked second and takes the
	   other branch's number type; if only the then-branch is untyped the order swaps */
	int free_ty = as_value && els != NONE && lit_target(exp) == NONE;
	int swap = free_ty && is_untyped(then) && !is_untyped(els);
	TypeId tt, te = TYPE_NOTHING;
	if (!swap) {
		tt = check_arm(then, dead, exp, as_value);
		if (r0) arm_leaves(n, then, els, as_value);
		acc_add(&acc, limit, NT(n), "the then-branch");
		snap_restore(s0); reach = r0;
		if (els != NONE) {
			te = check_arm(els, dead, free_ty && is_untyped(els) && !is_untyped(then) && type_is_num(tt) ? tt : exp, as_value);
			if (r0) arm_leaves(n, els, els, as_value);
		} else if (as_value) error_at(NT(n), "if used as a value needs an else");
		acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), els != NONE ? "the else-branch" : "the missing else");
	} else {
		te = check_arm(els, dead, exp, as_value);
		acc_add(&acc, limit, NT(els), "the else-branch");
		snap_restore(s0); reach = r0;
		tt = check_arm(then, dead, type_is_num(te) ? te : exp, as_value);
		acc_add(&acc, limit, NT(n), "the then-branch");
	}
	acc_finish(&acc);
	snap_free(&s0);
	if (!as_value) return set_type(n, reach ? TYPE_NOTHING : TYPE_NEVER);
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (TK(tt) == TY_NEVER && TK(te) == TY_NEVER) r = TYPE_NEVER;
	return set_type(n, r);
}

/* ---- match, x as V, if as, if let: a value narrowed to one variant ---- */
/* variant of an enum or member of an error set, by name */
static int variant_index(TypeId u, StrId name, TypeId *vt) {
	Type *t = &types.v[u];
	for (u32 i = 0; i < t->count; i++) if (tfields.v[t->fields + i].name == name) { *vt = tfields.v[t->fields + i].type; return (int)i; }
	return -1;
}
static u32 variant_tag(TypeId u, int idx) {
	if (TK(u) == TY_ERRSET) return types.v[tfields.v[types.v[u].fields + idx].type].tag;
	return (u32)idx;
}

static TypeId scrutinee(u32 scrut, int own, TypeId *ut, int *via_ptr, u32 tok) {
	TypeId t;
	if (own) t = check_value(scrut, NONE, MV_RET);
	else t = check_expr(scrut, NONE);
	*via_ptr = 0;
	TypeId u = t;
	if (TK(u) == TY_PTR) { *via_ptr = 1; u = types.v[u].a; if (own) error_at(tok, "own needs a value, not a pointer"); }
	*ut = u;
	if (TK(u) != TY_ENUM && TK(u) != TY_ERRSET && TK(u) != TY_BAD) {
		error_at(tok, "%s is not an enum or an error set", type_str(u));
		*ut = TYPE_BAD;
	}
	if (!own && type_is_own(u) && !is_place(scrut) && !*via_ptr && reach) error_at(tok, "result not consumed: match it with if own ... as");
	return t;
}

/* `if mut p as` narrowed a pointer for writing; only locals narrow now */
static void mut_narrowing(u32 n, u32 scrut) {
	if (!(NF(n) & F_MUT)) return;
	const char *x = node_str(scrut, 0, "p");
	const char *k = strcmp(x, "k") ? "k" : "k2";
	error_at(NT(n), "if mut is gone, a pointer does not narrow: write let %s = *%s, then if %s as ... { ... } and set *%s = %s", k, x, k, x, k);
}

/* the narrowing entry an arm or branch pushes */
static void narrow_push(u32 scrut, TypeId vt, TypeId u, int via_ptr, int all, int said) {
	if (!is_place(scrut)) return;
	Narrow w = {scrut, vt, u, types.v[u].payload_off, narrow_why(scrut, via_ptr), all, said != 0};   /* said: if mut has had its error */
	vpush(narrows, w);
	if (!w.why && (decls.v[node_ref[scrut]].flags & DF_MUT)) { DeclTok k = {node_ref[scrut], NT(scrut)}; vpush(narrowed_mut, k); }
}

/* inside the branch a narrowed local has the variant's type, so no write to it can store another variant;
   only a pointer to it taken before can, when one is kept: then it does not narrow */
static void narrow_mut_check(void) {
	for (u32 i = 0; i < narrowed_mut.n; i++) for (u32 j = 0; j < kept_ptrs.n; j++) {
		if (narrowed_mut.v[i].decl != kept_ptrs.v[j].decl || (i && narrowed_mut.v[i - 1].tok == narrowed_mut.v[i].tok)) continue;
		u32 line, col; tok_pos(kept_ptrs.v[j].tok, &line, &col);
		const char *x = str_of(decls.v[narrowed_mut.v[i].decl].name);
		const char *c = strcmp(x, "c") ? "c" : "c2";
		error_at(narrowed_mut.v[i].tok,
			"%s is let mut and a pointer into it is kept (line %u), which could change it while narrowed; narrow a copy: if let %s = %s as ...",
			x, line, c, x);
		break;
	}
}

static TypeId check_match_arms(u32 n, TypeId exp, int as_value);
/* if let k = x as E.{ ... }: the let of k first, in a scope the whole if is in */
static TypeId check_match(u32 n, TypeId exp, int as_value) {
	u32 bind = AS_LET(n);
	if (bind == NONE) return check_match_arms(n, exp, as_value);
	scope_push();
	check_stmt(bind);
	TypeId t = check_match_arms(n, exp, as_value);
	scope_pop(NT(n));
	return t;
}
static TypeId check_match_arms(u32 n, TypeId exp, int as_value) {
	u32 scrut = NA(n);
	u32 rec = NB(n);
	int own = (NF(n) & F_OWN) != 0;
	TypeId u; int via_ptr;
	scrutinee(scrut, own, &u, &via_ptr, NT(n));
	mut_narrowing(n, scrut);
	TypeId save_hint = generic_hint; generic_hint = u;
	TypeId named = resolve_type_name(extra.v[rec], 0);
	generic_hint = save_hint;
	if (TK(u) != TY_BAD && named != u && TK(named) != TY_BAD)
		error_at(NT(extra.v[rec]), "the match names %s but the value is %s", type_str(named), type_str(u));
	if (TK(u) == TY_BAD) u = named;
	if (TK(u) != TY_ENUM && TK(u) != TY_ERRSET) { set_type(n, TYPE_BAD); return TYPE_BAD; }
	type_layout(u, NT(n));
	u32 narms = extra.v[rec + 1];
	u32 seen_mask_n = types.v[u].count;
	TmpMark mark = tmp_mark();
	u8 *seen = (u8 *)tmp_take(seen_mask_n / 4 + 1);
	int has_else = 0;
	u32 else_arm = NONE;
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {0};
	int join_own = 0;   /* a variant of the shared arm being gathered has an own payload */
	TypeId rt = NONE; u32 rt_node = NONE;
	/* untyped constant arms wait until the typed arms have set the type (see check_if) */
	u32 *deferred = tmp_take(narms + 1); u32 ndef = 0;
	for (u32 i = 0; i < narms; i++) {
		u32 arm = extra.v[rec + 2 + i];
		snap_restore(s0); reach = r0;
		TypeId vt = NONE; int idx = -1;
		if (NX(arm)) { if (has_else) error_at(NT(arm), "else given twice"); has_else = 1; else_arm = arm; node_aux[arm] = NONE; }
		else {
			idx = variant_index(u, TOKSTR(NT(arm)), &vt);
			if (idx < 0) error_at(NT(arm), "%s has no variant %s", type_str(u), str_of(TOKSTR(NT(arm))));
			else {
			if (seen[idx]) error_at(NT(arm), "%s handled twice", str_of(TOKSTR(NT(arm))));
			seen[idx] = 1; node_aux[arm] = variant_tag(u, idx); node_type[arm] = vt;
		}
		}
		if (vt != NONE && type_is_own(vt)) join_own = 1;
		if (NF(arm) & F_ARMJOIN) continue;   /* the body is the next arm's */
		/* several variants: the value stays whole, and owns something only if one of them does */
		int holds_nothing = (NF(arm) & F_ARMSHARED) && !join_own;
		join_own = 0;
		if (NF(arm) & F_ARMSHARED) { vt = vt != NONE ? u : NONE; node_type[arm] = vt; }
		scope_push();
		u32 nmark = narrows.n;
		if (vt != NONE) {
			if (own) {
				if (NK(scrut) == N_IDENT) {
					u32 d = declare_local(D_LOCAL, NA(scrut), vt, NT(arm), DF_MUT | DF_SYNTH);
					node_ref[arm] = d;
				} else node_ref[arm] = NONE;
			} else if (vt != u) narrow_push(scrut, vt, u, via_ptr, 1, NF(n) & F_MUT);
		}
		int defer = as_value && lit_target(exp) == NONE && is_untyped(NA(arm));
		TypeId bt = defer ? NONE : check_branch(NA(arm), exp, as_value);
		if (defer) deferred[ndef++] = arm;
		else if (as_value) {
			if (rt == NONE || TK(rt) == TY_NEVER) { rt = bt; rt_node = NA(arm); }
			else if (exp == NONE) rt = unify_branches(rt_node, rt, NA(arm), bt, NT(arm));
		}
		narrows.n = nmark;
		/* the whole value bound by a shared arm of payload-less variants has nothing to release */
		if (holds_nothing && own && node_ref[arm] != NONE && decls.v[node_ref[arm]].aux != NONE) {
			u32 p = decls.v[node_ref[arm]].aux;
			if (!bit(p)) for (u32 q = p; q < paths.v[p].end; q++) setwhole(q);
		}
		scope_pop(NT(arm));
		acc_add(&acc, limit, NT(arm), NX(arm) ? "the else arm" : str_of(TOKSTR(NT(arm))));
	}
	if (!has_else) for (u32 i = 0; i < types.v[u].count; i++) if (!seen[i]) {
		error_at(NT(n), "%s.%s not handled", type_str(u), str_of(tfields.v[types.v[u].fields + i].name)); break;
	}
	if (has_else) {
		u32 i = 0;
		while (i < types.v[u].count && seen[i]) i++;
		if (i == types.v[u].count)
			error_at(NT(else_arm), "every %s of %s is handled: the else never runs", TK(u) == TY_ERRSET ? "error" : "variant", type_str(u));
	}
	acc_finish(&acc);
	snap_free(&s0);
	for (u32 i = 0; i < ndef; i++) {
		u32 arm = deferred[i];
		TypeId bt = check_branch(NA(arm), rt != NONE && type_is_num(rt) ? rt : exp, as_value);
		if (rt == NONE || TK(rt) == TY_NEVER) { rt = bt; rt_node = NA(arm); }
		else if (exp == NONE) rt = unify_branches(rt_node, rt, NA(arm), bt, NT(arm));
	}
	tmp_release(mark);
	if (!as_value) return set_type(n, reach ? TYPE_NOTHING : TYPE_NEVER);
	/* a later arm can widen the joined type (Circle, Circle, Rect makes Shape): every arm converts to the final one */
	if (exp == NONE && rt != NONE) for (u32 i = 0; i < narms; i++) {
		if (NF(extra.v[rec + 2 + i]) & F_ARMJOIN) continue;
		u32 b = NA(extra.v[rec + 2 + i]);
		coerce(b, node_type[b], rt, NT(b));
	}
	if (exp != NONE) rt = exp;
	return set_type(n, rt == NONE ? TYPE_BAD : rt);
}

static void check_ifas(u32 n) { check_ifas_v(n, NONE, 0); }
/* the V of x as V, x being of enum or error set u: its index, -1 after an error; the tag goes to node_aux[n] */
static int tested_variant(u32 n, TypeId u, u32 tn, TypeId *vtp) {
	TypeId save_hint = generic_hint; generic_hint = u;
	TypeId vt = resolve_type_name(tn, 1);
	generic_hint = save_hint;
	*vtp = vt;
	int idx = -1;
	if (TK(u) == TY_ENUM) {
		if ((types.v[vt].flags & TF_VARIANT) && types.v[vt].a == u) idx = (int)types.v[vt].b;
		else if (TK(vt) != TY_BAD) error_at(NT(tn), "%s is not a variant of %s", type_str(vt), type_str(u));
	} else if (TK(u) == TY_ERRSET) {
		/* Two modules may declare different errors with the same name. */
		for (u32 i = 0; i < types.v[u].count; i++) {
			if (tfields.v[types.v[u].fields + i].type == vt) { idx = (int)i; break; }
		}
		if (idx < 0 && TK(vt) != TY_BAD) error_at(NT(tn), "%s is not in %s", type_str(vt), type_str(u));
	}
	if (idx >= 0) { node_aux[n] = variant_tag(u, idx); type_layout(u, NT(n)); }
	return idx;
}

/* x as V as a value: the tag test alone, nothing narrows, so any place or value will do */
static TypeId check_is(u32 n) {
	TypeId u, vt; int via_ptr;
	scrutinee(NB(n), 0, &u, &via_ptr, NT(n));
	node_aux[n] = NONE;
	tested_variant(n, u, NA(n), &vt);
	return set_type(n, TYPE_BOOL);
}

/* as_value: if x as V then a else b used as a value; the rules of the if expression */
static TypeId check_ifas_branches(u32 n, TypeId exp, int as_value);
/* if let k = x as V: as check_match does */
static TypeId check_ifas_v(u32 n, TypeId exp, int as_value) {
	u32 bind = AS_LET(n);
	if (bind == NONE) return check_ifas_branches(n, exp, as_value);
	scope_push();
	check_stmt(bind);
	TypeId t = check_ifas_branches(n, exp, as_value);
	scope_pop(NT(n));
	return t;
}
static TypeId check_ifas_branches(u32 n, TypeId exp, int as_value) {
	u32 scrut = NA(n);
	lint_ifas_chain(n);
	u32 rec = NB(n);
	int own = (NF(n) & F_OWN) != 0;
	TypeId u; int via_ptr;
	scrutinee(scrut, own, &u, &via_ptr, NT(n));
	mut_narrowing(n, scrut);
	u32 tn = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2];
	TypeId vt;
	int idx = tested_variant(n, u, tn, &vt);
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {0};
	node_ref[n] = NONE;
	node_type[n] = vt;   /* the variant, for the statement form; the value form stores its result below */
	int free_ty = as_value && els != NONE && lit_target(exp) == NONE;
	int swap = free_ty && is_untyped(then) && !is_untyped(els);
	TypeId tt = NONE, te = NONE;
	for (int k = 0; k < 2; k++) {
		if (k) { snap_restore(s0); reach = r0; }
		if ((k == 0) != swap) {
			scope_push();
			u32 nmark = narrows.n;
			if (idx >= 0) {
				if (own) {
					if (NK(scrut) == N_IDENT) { node_ref[n] = declare_local(D_LOCAL, NA(scrut), vt, NT(n), DF_MUT | DF_SYNTH); }
				} else narrow_push(scrut, vt, u, via_ptr, 0, NF(n) & F_MUT);
			}
			if (extra.v[rec + 3] != NONE) check_value(extra.v[rec + 3], TYPE_BOOL, MV_BORROW);   /* the guard, with s narrowed */
			tt = check_branch(then, arm_hint(free_ty, then, els, te, exp), as_value);
			if (r0) arm_leaves(n, then, els, as_value);
			narrows.n = nmark;
			scope_pop(NT(then));
			acc_add(&acc, limit, NT(n), "the matching branch");
			continue;
		}
		if (own && els == NONE) error_at(NT(n), "if own x as V needs an else that consumes the other variants");
		else if (as_value && els == NONE) error_at(NT(n), "if used as a value needs an else");
		if (els != NONE) {
			TypeId hint = arm_hint(free_ty, els, then, tt, exp);
			if (own && NK(scrut) == N_IDENT) {
				/* the rest is still the whole value */
				scope_push();
				u32 d = declare_local(D_LOCAL, NA(scrut), u, NT(els), DF_MUT | DF_SYNTH);
				node_aux[els] = d;
				te = check_branch(els, hint, as_value);
				scope_pop(NT(els));
			} else te = check_branch(els, hint, as_value);
			if (r0) arm_leaves(n, els, els, as_value);
		}
		acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), "the else-branch");
	}
	if (te == NONE) te = TYPE_NOTHING;
	acc_finish(&acc);
	snap_free(&s0);
	if (!as_value) return reach ? TYPE_NOTHING : TYPE_NEVER;
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (TK(tt) == TY_NEVER && TK(te) == TY_NEVER) r = TYPE_NEVER;
	return set_type(n, r);
}

static void check_iflet(u32 n) { check_iflet_v(n, NONE, 0); }
/* as_value: if let x = v then a else b used as a value; the rules of the if expression */
static TypeId check_iflet_v(u32 n, TypeId exp, int as_value) {
	u32 rec = NA(n);
	u32 val = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2], ebind = extra.v[rec + 3];
	int own = (NF(n) & F_OWN) != 0;
	TypeId t = own ? check_value(val, NONE, MV_RET) : check_expr(val, NONE);
	int consumed = own || (type_is_own(t) && !is_place(val));
	if (own && reach && TK(t) != TY_PTR && TK(t) != TY_BAD && !type_is_own(t) && inst_ctx == NONE)
		error_at(NT(val), "%s is plain, nothing changes hands: drop the own", type_str(t));
	TypeId T = TYPE_BAD, E = NONE;
	int via_ptr = TK(t) == TY_PTR && TK(types.v[t].a) == TY_OPT;
	if (via_ptr) {
		/* through a pointer to an optional the binding points at the payload: *mut T when written `mut` */
		int pmut = types.v[t].b != 0, bmut = (NF(n) & F_MUT) != 0;
		if (own) error_at(NT(val), "own does not apply to a pointer: if let through %s borrows", type_str(t));
		if (bmut && !pmut) error_at(NT(n), "mut needs a *mut ?T: %s is read-only", type_str(t));
		T = type_ptr(types.v[types.v[t].a].a, bmut && pmut);
	}
	else if (TK(t) == TY_OPT) T = types.v[t].a;
	else if (TK(t) == TY_RESULT) {
		T = types.v[t].a; E = types.v[t].b;
		if (T == TYPE_NOTHING && TOKSTR(NT(n)) != S_blank) {
			error_at(NT(n), "%s has no value to bind: handle the error with orelse (... orelse return), or write if let _ = ... { ... } else err { ... }", type_str(t));
			T = TYPE_BAD;
		}
		/* if let _ = save() { ... } alone would drop the error unseen */
		else if (T == TYPE_NOTHING && els == NONE)
			error_at(NT(n), "if let _ = ... with no else drops the %s: hand it up with orelse return, handle it with orelse err { ... }, add else err { ... }, or drop it on purpose with let _ = ...",
				type_str(E));
	}
	else if (TK(t) == TY_PTR && TK(types.v[t].a) == TY_RESULT)
		error_at(NT(val), "if let through a pointer needs an optional, not %s", type_str(t));
	else if (TK(t) != TY_BAD) error_at(NT(val), "if let needs an optional or a T | E, not %s", type_str(t));
	if (reach && !own && !via_ptr && is_place(val) && TK(t) != TY_BAD) {
		if (TK(t) == TY_OPT && type_is_nocopy(T))
			error_at(NT(val), "%s cannot be copied: share it by pointer (&...)", type_str(T));
		else if (TK(t) == TY_RESULT && (type_is_nocopy(T) || (ebind != NONE && type_is_nocopy(E))))
			error_at(NT(val), "%s cannot be copied: share it by pointer (&...)", type_str(type_is_nocopy(T) ? T : E));
	}
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {0};
	int free_ty = as_value && els != NONE && lit_target(exp) == NONE;
	int swap = free_ty && is_untyped(then) && !is_untyped(els);
	TypeId tt = NONE, te = NONE;
	node_aux[n] = NONE;
	for (int k = 0; k < 2; k++) {
		if (k) { snap_restore(s0); reach = r0; }
		if ((k == 0) != swap) {
			scope_push();
			/* like let: read-only unless written `if let mut x` or handed over with own */
			int fl = consumed ? DF_MUT : (NF(n) & F_MUT) ? (DF_MUT | (type_is_own(T) ? DF_BORROW : 0)) : (DF_RO | (type_is_own(T) ? DF_BORROW : 0));
			if (!consumed && (NF(n) & F_MUT)) check_launder(val, T, NT(n));
			/* if let _ = save() on a Nothing | E binds nothing: the local only answers the editor's hover */
			if (T == TYPE_NOTHING && (NF(n) & F_MUT)) error_at(NT(n), "cannot mark _ as mut");
			node_ref[n] = declare_local(D_LOCAL, TOKSTR(NT(n)), T, NT(n), fl);
			/* the payload is as much on the stack as the subject, and a copy of it holds what the subject held */
			if ((via_ptr || type_has_stack_view(T)) && stack_addr(val)) decls.v[node_ref[n]].flags |= DF_STACKPTR;
			u32 guard = extra.v[rec + 4];
			if (guard != NONE) {   /* if let v = o and v > 1: a false guard must not drop an own value */
				if (consumed && (type_is_own(T) || (E != NONE && type_is_own(E))))
					error_at(NT(guard), "an own value cannot be guarded: a false guard would drop it; nest the if");
				check_value(guard, TYPE_BOOL, MV_BORROW);
			}
			tt = check_branch(then, arm_hint(free_ty, then, els, te, exp), as_value);
			if (r0) arm_leaves(n, then, els, as_value);
			scope_pop(NT(then));
			acc_add(&acc, limit, NT(n), "the then-branch");
			continue;
		}
		if (as_value && els == NONE) error_at(NT(n), "if used as a value needs an else");
		scope_push();
		if (ebind != NONE) {
			/* the subject failed already */
			if (E == NONE && TK(t) == TY_BAD) node_aux[n] = declare_local(D_LOCAL, TOKSTR(ebind), TYPE_BAD, ebind, DF_RO);
			else if (E == NONE) error_at(ebind, "none has nothing to bind");
			else {
				node_aux[n] = declare_local(D_LOCAL, TOKSTR(ebind), E, ebind, consumed ? DF_MUT : (DF_RO | (type_is_own(E) ? DF_BORROW : 0)));
				if (type_has_stack_view(E) && stack_addr(val)) decls.v[node_aux[n]].flags |= DF_STACKPTR;
			}
		} else if (E != NONE && consumed && type_is_own(E)) error_at(NT(n), "the error is own and not consumed, bind it: else e { ... }");
		if (els != NONE) {
			te = check_branch(els, arm_hint(free_ty, els, then, tt, exp), as_value);
			if (r0) arm_leaves(n, els, els, as_value);
		}
		scope_pop(els != NONE ? NT(els) : NT(n));
		acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), "the else-branch");
	}
	if (te == NONE) te = TYPE_NOTHING;
	acc_finish(&acc);
	snap_free(&s0);
	if (!as_value) return reach ? TYPE_NOTHING : TYPE_NEVER;
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (TK(tt) == TY_NEVER && TK(te) == TY_NEVER) r = TYPE_NEVER;
	return set_type(n, r);
}

/* ---- orelse ---- */
/* x orelse ... where x is neither an optional nor a T | E; m[k] on a Map is named the read that may miss */
static COLD void orelse_misuse(u32 n, TypeId lt, u32 kind, u32 rhs) {
	u32 l = NA(n);
	TypeId bt = NK(l) == N_INDEX ? node_type[NA(l)] : NONE;
	if (bt != NONE && TK(bt) == TY_PTR) bt = types.v[bt].a;
	if (bt != NONE && TK(bt) == TY_MAP) {
		const char *fb = kind == ORELSE_EXPR && !is_stmt_kind(rhs) ? node_str(rhs, 1, "...") : "...";
		error_at(NT(l), "%s panics when the key is missing, so it takes no orelse: get(%s, %s) orelse %s is the read that may miss",
			node_str(l, 0, "m[k]"), arg_text(NA(l)), node_str(NB(l), 0, "k"), fb);
	} else error_at(NT(n), "orelse needs an optional or a T | E, not %s", type_str(lt));
}

/* x orelse return, the return bare, in a function that returns a value: what x failed with is handed up. The error of a
   T | E in a function returning a U | F (Nothing | F included) is taken as orelse err { return err }, so it widens and is
   consumed as that does; an optional's none in a function returning an optional as orelse return none. In Nothing | F, an
   optional's bare orelse return leaves early (succeeding with Nothing) as in Nothing, so it never enters here. Otherwise
   the two do not mix: an error is never dropped into a none, and a none is no error. Returns 1 when the mix was reported:
   err is then of no type. */
static int orelse_return_up(u32 n, TypeId lt, TypeId E) {
	u32 rec = NB(n), ret = extra.v[rec + 2], tok = NT(ret);
	if (E == NONE && TK(fret) == TY_OPT) {
		u32 value = mk_node(N_NONE, 0, 0, tok, 0, 0);
		nodes.v[ret].a = value;
		return 0;
	}
	int mixed = TK(lt) != TY_BAD && (E == NONE || TK(fret) != TY_RESULT);
	if (mixed && E != NONE)
		error_at(tok, "orelse return hands the error up, and this function returns %s: write orelse err { ... } and say what becomes of the %s",
			type_str(fret), type_str(E));
	else if (mixed)
		error_at(tok, "orelse return hands an error up, and %s has none: write orelse return ... with the error or the value", type_str(lt));
	u32 name = synth_tok(tok, "err");
	u32 value = mk_node(N_IDENT, 0, 0, name, TOKSTR(name), 0);
	nodes.v[ret].a = value;
	u32 first = extra.n;
	vpush(extra, ret);
	u32 block = mk_node(N_BLOCK, 0, 0, tok, first, 1);
	extra.v[rec] = ORELSE_BLOCK; extra.v[rec + 1] = name; extra.v[rec + 2] = block;
	return mixed;
}

/* a bare orelse return reads as handing up what failed, so it must not drop an error or turn a none into success:
   on a T | E in Nothing it would drop the error, on a ?T in Nothing | F it would succeed. The braces, orelse { return },
   leave on purpose. */
static void orelse_return_leaves(u32 n, TypeId lt, TypeId E) {
	u32 rec = NB(n), ret = extra.v[rec + 2];
	if (extra.v[rec] != ORELSE_EXPR || NK(ret) != N_RETURN || NA(ret) != NONE) return;
	if (E != NONE && fret == TYPE_NOTHING)
		error_at(NT(ret), "orelse return here drops the %s: this function returns Nothing. Write orelse err { ... } and say what becomes of it, orelse _ { return } to drop it on purpose, or return Nothing | %s",
			type_str(E), type_str(E));
	else if (E == NONE && TK(lt) == TY_OPT && type_void_result(fret))
		error_at(NT(ret), "orelse return on %s would succeed with none: this function returns %s. Write orelse return with the error, or orelse { return } to succeed on purpose",
			type_str(lt), type_str(fret));
}

static TypeId check_orelse(u32 n, TypeId exp) {
	u32 rec = NB(n);
	TypeId lt = check_value(NA(n), NONE, MV_MOVE);
	TypeId T = TYPE_BAD, E = NONE;
	/* through a *?T or a *mut ?T, as if let: a pointer to the payload, borrowed, as writable as the pointer */
	if (TK(lt) == TY_PTR && TK(types.v[lt].a) == TY_OPT) {
		T = type_ptr(types.v[types.v[lt].a].a, types.v[lt].b != 0);
		lt = types.v[lt].a;
	}
	else if (TK(lt) == TY_OPT) T = types.v[lt].a;
	else if (TK(lt) == TY_RESULT) { T = types.v[lt].a; E = types.v[lt].b; }
	else if (TK(lt) != TY_BAD) orelse_misuse(n, lt, extra.v[rec], extra.v[rec + 2]);
	int mixed = 0;   /* a bare orelse return that had nothing to hand up, reported */
	orelse_return_leaves(n, lt, E);
	u32 up = orelse_up;
	if (extra.v[rec] == ORELSE_EXPR && NK(extra.v[rec + 2]) == N_RETURN && NA(extra.v[rec + 2]) == NONE
		&& fret != TYPE_NOTHING && fret != TYPE_BAD && !(E == NONE && type_void_result(fret))
		&& (TK(lt) == TY_OPT || TK(lt) == TY_RESULT || TK(lt) == TY_BAD))
		{ up = orelse_up; orelse_up = NT(extra.v[rec + 2]); mixed = orelse_return_up(n, lt, E); }
	u32 kind = extra.v[rec], bind = extra.v[rec + 1], rhs = extra.v[rec + 2];
	/* return find(key) orelse Missing(...): where a T | E is wanted, the value and the fallback each convert to it */
	if (exp != NONE && TK(exp) == TY_RESULT && T != exp && TK(T) != TY_BAD && convertible(T, exp)) T = exp;
	u32 limit = paths.n;
	Acc acc = {0};
	acc_add(&acc, limit, NT(n), "the value path");
	node_aux[n] = NONE;
	if (kind == ORELSE_EXPR) {
		if (is_stmt_kind(rhs)) check_stmt(rhs);
		else check_value(rhs, T, MV_MOVE);
		if (E != NONE && type_is_own(E)) error_at(NT(n), "e not consumed, bind it: orelse e { ... }");
	} else {
		scope_push();
		if (bind != NONE) {
			/* the subject failed already */
			if (mixed || (E == NONE && TK(T) == TY_BAD)) node_aux[n] = declare_local(D_LOCAL, TOKSTR(bind), TYPE_BAD, bind, DF_RO);
			else if (E == NONE) error_at(bind, "none has nothing to bind");
			else {
				node_aux[n] = declare_local(D_LOCAL, TOKSTR(bind), E, bind, type_is_own(E) ? DF_MUT : DF_RO);
				if (type_has_stack_view(E) && stack_addr(NA(n))) decls.v[node_aux[n]].flags |= DF_STACKPTR;
			}
		} else if (E != NONE && type_is_own(E)) error_at(NT(n), "e not consumed, bind it: orelse e { ... }");
		if (bind == NONE) lint_orelse_braces(n, rhs, TK(lt) == TY_OPT);
		check_block_value(rhs, T);
		scope_pop(NT(rhs));
	}
	orelse_up = up;
	acc_add(&acc, limit, NT(rhs), "the orelse branch");
	acc_finish(&acc);
	return set_type(n, T);
}

/* ---- literals and casts ---- */

/* [N]T(fill = x) and [N]T[a, b, c], and a plain [a, b, c] where a [N]T is expected */
static TypeId check_fixedlit(u32 n) {
	TypeId t = resolve_type(NA(n));
	u32 rec = NB(n), kind = extra.v[rec], cnt = extra.v[rec + 1];
	TypeId et = TK(t) == TY_FIXED ? types.v[t].a : NONE;
	node_aux[n] = 0;
	if (kind == 0) {
		u32 x = extra.v[rec + 2];
		if (et != NONE && type_is_nocopy(et)) {
			error_at(NT(n), "%s cannot be filled: %s cannot be copied", type_str(t), type_str(et));
			check_expr(x, et);
		} else if (et != NONE && TK(et) == TY_FIXED) {
			/* [8][8]Cell(fill = Cell.Empty) fills every Cell; a [8]Cell fill fills each row. node_aux is how many
			   levels down the fill goes: gen fills the whole block flat, nested [N]T being contiguous */
			int list = NK(x) == N_FIXEDLIT || NK(x) == N_ARRAYLIT;
			TypeId vt = NK(x) == N_ARRAYLIT ? et : peek_arg_w(x, 0);   /* a peek would fix [1, 2] as an Array */
			TypeId at = et; u32 depth = 0;
			while (at != vt && TK(at) == TY_FIXED) { at = types.v[at].a; depth++; }
			if (at != vt && list) { at = et; depth = 0; }   /* no level matched: convert to the leaf, a list to a row */
			check_value(x, at, MV_MOVE);
			node_aux[n] = depth;
		} else check_value(x, et, MV_MOVE);
	}
	else {
		if (et != NONE && cnt != types.v[t].b) error_at(NT(n), "%s needs exactly %u elements, got %u", type_str(t), types.v[t].b, cnt);
		for (u32 i = 0; i < cnt; i++) check_value(extra.v[rec + 2 + i], et, MV_MOVE);
	}
	return set_type(n, t);
}

static int is_some_call(u32 n);
static int literal_constant(u32 n, int depth) {
	if (depth > 64) return 0;
	if (node_cfl[n] & (C_FOLD | C_FNADDR)) return 1;
	switch (NK(n)) {
	case N_NONE: case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: case N_STR: case N_EMBED: return 1;
	/* only what gen's constant_bytes can lay out: arithmetic counts once it folded (2 * GIB does not) */
	case N_UN: return NX(n) == T_MINUS && (NK(NA(n)) == N_INT || NK(NA(n)) == N_FLOAT);
	case N_NAMED: return literal_constant(NA(n), depth+1);
	case N_CAST: return NX(n) != CAST_TAG && literal_constant(NB(n), depth+1);
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n]; return d != NONE && decls.v[d].kind == D_STATIC && (decls.v[d].flags & DF_RO) && literal_constant(NA(decls.v[d].node), depth + 1);
	}
	case N_TYPEREF: return type_payloadless(node_type[n]) || ((types.v[node_type[n]].flags & TF_VARIANT) && types.v[node_type[n]].count == 0);
	case N_CALL: {
		if (is_some_call(n)) return literal_constant(extra.v[NB(n) + 1], depth + 1);   /* some(v) is as constant as v */
		if (NK(NA(n)) != N_TYPEREF || node_ref[n] != NONE) return 0;   /* a literal, not a call of the type's constructor */
		u32 rec = NB(n); for (u32 i = 0; i < extra.v[rec]; i++) if (!literal_constant(extra.v[rec + 1 + i], depth + 1)) return 0; return 1;
	}
	case N_ARRAYLIT: case N_ANONLIT:
		for (u32 i = 0; i < NB(n); i++) if (!literal_constant(extra.v[NA(n) + i], depth + 1)) return 0;
		return 1;
	default: return 0;
	}
}

static TypeId check_arraylit(u32 n, TypeId exp) {
	TypeId held = exp;   /* what a ?T or a T | E wants of the list: ?[]Str, [3]u8 | E */
	while (held != NONE && (TK(held) == TY_OPT || TK(held) == TY_RESULT)) held = types.v[held].a;
	if (!NB(n) && held != NONE && TK(held) == TY_SLICE && types.v[held].b == 1)
		return set_type(n, held);   /* an empty writable view needs no backing storage */
	if (held != NONE && TK(held) == TY_FIXED) {
		TypeId fe = types.v[held].a;
		if (NB(n) != types.v[held].b) error_at(NT(n), "%s needs exactly %u elements, got %u", type_str(held), types.v[held].b, NB(n));
		for (u32 i = 0; i < NB(n); i++) check_value(extra.v[NA(n) + i], fe, MV_MOVE);
		return set_type(n, held);
	}
	/* the element type the context asks for: Array[T], Slice[T], []T, []mut T */
	TypeId et = NONE, ex = held != NONE && TK(held) == TY_PTR ? types.v[held].a : held;
	if (ex != NONE && (TK(ex) == TY_ARRAY || TK(ex) == TY_SLICE) && TK(types.v[ex].a) != TY_TPARAM) et = types.v[ex].a;
	/* else the first typed element decides it, and untyped constants take it: [-1.0, t, 0.0] */
	int ctx = et != NONE;
	int lists_save = lint_lists_off;
	if (!ctx) lint_lists_off = 1;   /* [[2]int[0, 1], [2]int[1, 0]]: the first element's type is no context the others could drop */
	for (int pass = 0; pass < 2; pass++)
		for (u32 i = 0; i < NB(n); i++) {
			u32 e = extra.v[NA(n) + i];
			if ((!ctx && is_untyped(e)) != pass) continue;
			if (et == NONE) { TypeId t0 = check_value(e, NONE, MV_MOVE); et = decay(t0); if (et != t0) coerce(e, t0, et, NT(e)); }
			else check_value(e, et, MV_MOVE);
		}
	lint_lists_off = lists_save;
	if (et == NONE) { error_at(NT(n), "cannot infer the element type of []"); return set_type(n, TYPE_BAD); }
	if (TK(et) == TY_NONE_LIT) error_at(NT(n), "cannot infer the element type");
	/* [] is the null Array: it has no static buffer a write could reach, so it is not a constant list */
	if (!type_is_nocopy(et) && literal_constant(n, 0)) { node_cfl[n] |= NB(n) ? C_STATIC_LITERAL | C_RO : C_RO; return set_type(n, type_array(et)); }
	return set_type(n, type_fixed(et, NB(n), NT(n)));
}

static TypeId check_anonlit(u32 n, TypeId exp) {
	u32 na = NB(n);
	TypeId t = NONE;
	if (exp != NONE && TK(exp) == TY_STRUCT && types.v[exp].name == NONE) t = exp;
	u32 rec;
	if (t == NONE) {
		/* the values first, their fields kept aside: checking one may add types and fields of its own */
		TField fs_small[16], *fs = na <= 16 ? fs_small : xrealloc(NULL, na * sizeof *fs);
		for (u32 i = 0; i < na; i++) {
			u32 a = extra.v[NA(n) + i];
			TField f = {NK(a) == N_NAMED ? TOKSTR(NT(a)) : NONE, TYPE_BAD, 0, NT(a), 0};
			if (NK(a) != N_NAMED) error_at(NT(a), "struct literals name every field");
			else f.type = check_value(NA(a), NONE, MV_MOVE);
			fs[i] = f;
		}
		/* intern by shape */
		for (TypeId o = TYPE_FIXED_COUNT; o < types.n && t == NONE; o++) {
			Type *a = &types.v[o];
			if (a->kind != TY_STRUCT || a->name != NONE || a->count != na || (a->flags & TF_VARIANT)) continue;
			u32 i = 0;
			while (i < na && tfields.v[a->fields + i].name == fs[i].name && tfields.v[a->fields + i].type == fs[i].type) i++;
			if (i == na) t = o;
		}
		if (t == NONE) {
			t = type_new(TY_STRUCT, NONE);
			types.v[t].fields = tfields.n; types.v[t].count = na;
			for (u32 i = 0; i < na; i++) vpush(tfields, fs[i]);
		}
		if (fs != fs_small) free(fs);
		type_layout(t, NT(n));
		rec = extra.n;   /* after the field values: checking a call adds to extra */
		for (u32 i = 0; i < na; i++) vpush(extra, NA(extra.v[NA(n) + i]));
	} else {
		u32 nf = types.v[t].count;
		u32 res_small[64], *res = nf <= 64 ? res_small : xrealloc(NULL, nf * sizeof *res);
		for (u32 i = 0; i < nf; i++) res[i] = NONE;
		for (u32 i = 0; i < na; i++) {
			u32 a = extra.v[NA(n) + i];
			int idx = -1;
			if (NK(a) == N_NAMED) tfield_type(t, TOKSTR(NT(a)), NULL, &idx);
			if (idx < 0) { error_at(NT(a), "%s has no field %s", type_str(t), NK(a) == N_NAMED ? str_of(TOKSTR(NT(a))) : "?"); continue; }
			res[idx] = NA(a);
			check_value(NA(a), tfields.v[types.v[t].fields + idx].type, MV_MOVE);
		}
		rec = extra.n;
		for (u32 i = 0; i < nf; i++) {
			if (res[i] == NONE) error_at(NT(n), "missing field %s", str_of(tfields.v[types.v[t].fields + i].name));
			vpush(extra, res[i]);
		}
		if (res != res_small) free(res);
	}
	node_aux[n] = rec;
	return set_type(n, t);
}

/* a variant with nothing in it, of an enum whose other variants may carry payloads: Act.Quit */
static int bare_variant(TypeId t) {
	Type *v = &types.v[t];
	return v->kind == TY_STRUCT && (v->flags & TF_VARIANT) && v->count == 0 && TK(v->a) == TY_ENUM;
}
static int enum_value(TypeId t) {
	Type *v = &types.v[t];
	return v->kind == TY_ENUM || (v->kind == TY_STRUCT && (v->flags & TF_VARIANT) && TK(v->a) == TY_ENUM);
}

/* a *fn or ?*fn without #unsafe: only a function's name or a checked conversion makes one */
static int safe_fnptr(TypeId t) {
	if (type_opt_niche(t)) t = types.v[t].a;
	return TK(t) == TY_FNPTR && !(types.v[t].flags & TF_UNSAFE);
}
/* the *#unsafe fn spelling of a *fn type, for a hint */
static COLD const char *unsafe_fnptr_str(TypeId t) {
	const char *s = type_str(t);
	if (!strncmp(s, "*#alloc fn", 10)) return xfmt("*#alloc #unsafe fn%s", s + 10);
	return xfmt("*#unsafe fn%s", s + 3);
}

static TypeId check_cast(u32 n) {
	TypeId to = resolve_type(NA(n));
	TypeId from = check_value(NB(n), NONE, MV_BORROW);
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_BAD || t->kind == TY_BAD) return set_type(n, to);
	if (NX(n) == CAST_TAG) {   /* #tag(x): the variant number of any enum value */
		if (!enum_value(from)) error_at(NT(n), "#tag takes an enum value, not %s", type_str(from));
		return set_type(n, to);
	}
	if (NX(n) == CAST_CHECKED) { /* u8(x): numbers only, checked when it narrows */
		if (type_is_int(to) && (type_payloadless(from) || bare_variant(from))) return set_type(n, to);   /* int(c): the tag, 0 for the first variant */
		if (type_is_int(to) && enum_value(from))
			error_at(NT(n), "%s(x) takes a variant without payload, not %s; #tag(x) gives the variant number", type_str(to), type_str(from));
		else
		if (!type_is_num(from) && f->kind != TY_BOOL)
			error_at(NT(n), "%s(x) converts numbers, not %s; use #cast for other conversions", type_str(to), type_str(from));
		return set_type(n, to);
	}
	if (NX(n) != CAST_PLAIN) { /* #bitcast */
		/* sizes are filled in lazily: a type nothing has used yet still reads as size 0 */
		type_layout(from, NT(n)); type_layout(to, NT(n));
		f = &types.v[from]; t = &types.v[to];
		if (!type_is_scalar(from) || !type_is_scalar(to) || f->size != t->size) error_at(NT(n), "#bitcast between sizes %u and %u", f->size, t->size);
		/* also *fn to *fn: the result would be a safe pointer with the wrong signature, called with no mark.
		   Code that erases a type keeps a *#unsafe fn instead (std/web.pmr) */
		else if (from != to && safe_fnptr(to)) error_at(NT(n), "#bitcast cannot produce a safe *fn; use #cast(*#unsafe fn(...), ...)");
		return set_type(n, to);
	}
	if (t->kind == TY_FNPTR && from != to) {
		/* C's function pointer, from dlsym or a vtable: the checker vouches for nothing behind it */
		int src = f->kind == TY_PTR || f->kind == TY_FNPTR || type_is_int(from);
		if (!src) error_at(NT(n), "#cast cannot turn %s into %s", type_str(from), type_str(to));
		else if (!(t->flags & TF_UNSAFE))
			error_at(NT(n), "#cast cannot produce a safe %s; write #cast(%s, ...) and call it with #unsafe", type_str(to), unsafe_fnptr_str(to));
		else if (f->kind != TY_FNPTR) ffi_check(to, NT(n));
		return set_type(n, to);
	}
	int ok = 0;
	if (f->kind == TY_FNPTR && (t->kind == TY_PTR || (type_is_int(to) && type_bits(to) == 64))) ok = 1;   /* a callback handed to C as a void* */
	if (f->kind == TY_FNPTR && from == to) ok = 1;
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) ok = 1;
	if (f->kind == TY_PTR && t->kind == TY_PTR) ok = 1;
	if (f->kind == TY_PTR && type_is_int(to) && type_bits(to) == 64) ok = 1;
	if (type_is_int(from) && t->kind == TY_PTR) ok = 1;
	if (type_is_int(from) && t->kind == TY_BOOL) ok = 1;
	if ((type_payloadless(from) || bare_variant(from)) && type_is_int(to)) ok = 1;
	if (!ok && type_is_int(to) && enum_value(from))
		error_at(NT(n), "#cast takes a variant without payload, not %s; #tag(x) gives the variant number", type_str(from));
	else if (!ok) error_at(NT(n), "#cast cannot turn %s into %s", type_str(from), type_str(to));
	if (ok) lint_cast(n, from, to);
	return set_type(n, to);
}

/* ---- operators ---- */

/* An operator on a struct, enum, Str or Handle calls a function of the left operand's type, found like
   index is (functions chapter, 3a): a + b is op::add(a, b), a == b is op::eq(a, b), a != b is not op::eq(a, b),
   and the four orderings read the Ordering that op::cmp(a, b) returns. The left operand decides. */
static enum HookKind binary_hook(int op) {
	switch (op) {
	case T_PLUS: return H_ADD;
	case T_MINUS: return H_SUB;
	case T_STAR: return H_MUL;
	case T_SLASH: return H_DIV;
	case T_PERCENT: return H_REM;
	case T_EQEQ: case T_NE: return H_EQ;
	case T_LT: case T_LE: case T_GT: case T_GE: return H_CMP;
	}
	return H_COUNT;
}
static int op_overloadable(TypeId t) {
	int k = TK(t);
	return k == TY_STRUCT || k == TY_ENUM || k == TY_STR || k == TY_STRING;
}
/* the type's module declares the hook, but not pub: this module, another one, cannot call it */
static COLD int op_is_private(enum HookKind fn, TypeId t) {
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	u32 tmod = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
	if (tmod == NONE || tmod == cur_mod) return 0;
	u32 d = impl_in(std_hooks[fn], t, tmod);
	return d != NONE && decls.v[d].kind == D_FN && !(decls.v[d].flags & DF_PUB);
}
/* rewrites node n, `a op b` with a of a type that has the hook, into the call, and checks it */
static TypeId bin_by_call(u32 n, enum HookKind fn, TypeId exp) {
	int op = NX(n);
	u32 a = NA(n), b = NB(n), tok = NT(n);
	u32 rec = extra.n;
	vpush(extra, 1); vpush(extra, b);
	if (op == T_NE) {
		u32 call = mk_node(N_DOTCALL, 0, fn, synth_tok(tok, hook_names[fn]), a, rec);
		node_cfl[call] |= C_USERIDX;
		NK(n) = N_UN; NX(n) = T_NOT; NA(n) = call; NB(n) = 0;
	} else if (op == T_LT || op == T_LE || op == T_GT || op == T_GE) {
		u32 call = mk_node(N_DOTCALL, 0, fn, synth_tok(tok, hook_names[fn]), a, rec);
		node_cfl[call] |= C_USERIDX;
		/* int(op::cmp(a, b)) < 1 and so on: the tags of Ordering.Less, Equal and Greater are 0, 1 and 2 */
		u32 tag = mk_node(N_CAST, 0, CAST_CHECKED, synth_tok(tok, "int"), mk_node(N_TY_NUM, 0, 0, tok, 0, 0), call);
		vpush(nums, 1);
		u32 one = mk_node(N_INT, 0, 0, tok, nums.n - 1, 0);
		NA(n) = tag; NB(n) = one;
	} else {
		NK(n) = N_DOTCALL; NX(n) = fn; NT(n) = synth_tok(tok, hook_names[fn]); NA(n) = a; NB(n) = rec;
		node_cfl[n] |= C_USERIDX;
	}
	return check_expr(n, exp);
}

/* o == some(v) and o == p, with o and p of type ?T: equal when both are none, or both hold values equal by T's
   own ==, which a number, bool, pointer, Str or enum without payloads has by itself and any other T by an op::eq(T, T)
   -> bool; an enum against a variant without fields compares the tags. A bare o == v is refused: when o's type
   changes from T to ?T, an old o == 0 would compile on and always be false */
static int is_some_call(u32 n) {
	return NK(n) == N_CALL && (node_cfl[n] & C_BUILTIN) && node_ref[n] == BI_SOME && NB(n) != NONE && extra.v[NB(n)] == 1;
}
/* how two values of t inside optionals compare: 1 by themselves, 2 by the op::eq it puts in *eq, 0 not at all */
static int opt_payload_eq(TypeId t, u32 *eq) {
	int kind = TK(t);
	*eq = NONE;
	if (type_is_num(t) || kind == TY_BOOL || kind == TY_PTR || kind == TY_STR || type_payloadless(t)) return 1;
	if (!op_overloadable(t) || type_is_own(t) || type_is_nocopy(t)) return 0;
	u32 d = value_impl(H_EQ, t);
	if (d == NONE || (decls.v[d].flags & (DF_INLINE | DF_GENERIC))) return 0;
	Sig *s = &sigs.v[decls.v[d].aux];
	if (s->np != 2 || s->ret != TYPE_BOOL || sparams.v[s->pstart].type != t || sparams.v[s->pstart + 1].type != t) return 0;
	*eq = d;
	return 2;
}
static int opt_compare_ok(u32 n, u32 a, TypeId ta, u32 b, TypeId tb) {
	if (NX(n) != T_EQEQ && NX(n) != T_NE) return 0;
	/* the optional is a's, unless a is the some(v) of some(v) == o */
	int left = TK(ta) == TY_OPT && !(TK(tb) == TY_OPT && is_some_call(a) && !is_some_call(b));
	TypeId opt = left ? ta : tb, other_t = left ? tb : ta;
	u32 other = left ? b : a;
	int bare = TK(other_t) != TY_OPT, both = 0;
	TypeId inner = types.v[opt].a;
	if (!bare && !is_some_call(other)) {   /* o == p */
		if (types.v[other_t].a != inner) return 0;
		both = 1;
		other_t = inner;
	} else if (!bare) {
		u32 call = other;
		other = extra.v[NB(other) + 1];
		other_t = node_type[other];
		/* some(7) was checked with no type to aim at: a constant takes the optional's number type, as a bare 7 would */
		if (other_t != inner && type_is_num(inner) && is_untyped(other)) {
			other_t = check_expr(other, inner);
			if (other_t == inner) set_type(call, opt);
		}
	}
	u32 eq;
	if (!opt_payload_eq(inner, &eq) && (both || !(TK(inner) == TY_ENUM && bare_variant(other_t) && types.v[other_t].a == inner)))
		return 0;   /* o == some(Shape.Dot): the tags alone */
	if (other_t != inner) {
		if (type_is_num(other_t) && type_is_num(inner) && widen_ok(other_t, inner)) conv_set(other, inner);
		else if (!type_is_num(other_t) && convertible(other_t, inner)) coerce(other, other_t, inner, NT(n));
		else return 0;
	}
	node_cfl[n] |= C_OPTCMP;
	if (bare) {   /* the comparison is understood, so the error can show it with some(...) */
		const char *o = arg_text(left ? a : b), *v = arg_text(other), *op = tok_name(NX(n));
		if (left) error_at(NT(n), "%s compares with none or with some(v), not with a bare value: write %s %s some(%s)", type_str(opt), o, op, v);
		else error_at(NT(n), "%s compares with none or with some(v), not with a bare value: write some(%s) %s %s", type_str(opt), v, op, o);
		return 1;
	}
	if (eq != NONE) { vpush(opt_eqs, n); vpush(opt_eqs, eq); mark_fn_used(eq); }
	return 1;
}

/* why values of t, which opt_payload_eq turned down, have no == */
static COLD const char *opt_no_eq(TypeId t) {
	static __thread char why[256];
	TypeId whole = (types.v[t].flags & TF_VARIANT) ? types.v[t].a : t;
	if (type_is_own(t)) snprintf(why, sizeof why, "its values are own");
	else if (type_is_nocopy(t)) snprintf(why, sizeof why, "its values cannot be copied");
	else if (op_overloadable(whole) && std_impl(H_EQ, whole) != NONE)
		snprintf(why, sizeof why, "its op::eq is not op::eq(a: %s, b: %s) -> bool", type_str(whole), type_str(whole));
	else if (op_overloadable(whole) && op_is_private(H_EQ, whole))
		snprintf(why, sizeof why, "the op::eq of %s is not pub, and this is another module", type_str(whole));
	else snprintf(why, sizeof why, "%s has no == of its own", type_str(t));
	return why;
}

/* o == p, o < 3, o == v of the wrong type: what opt_compare_ok turned down, and the form that says it */
static COLD void opt_compare_say(u32 n, u32 a, TypeId ta, u32 b) {
	int left = TK(ta) == TY_OPT && !(TK(node_type[b]) == TY_OPT && is_some_call(a) && !is_some_call(b));   /* as opt_compare_ok */
	u32 opt = left ? a : b, other = left ? b : a;
	TypeId ot = node_type[opt], inner = types.v[ot].a;
	const char *op = tok_name(NX(n));
	int in_some = 0, eq = NX(n) == T_EQEQ || NX(n) == T_NE;
	if (is_some_call(other)) { other = extra.v[NB(other) + 1]; in_some = 1; }   /* the value in some(...) is what the test is about */
	else if (TK(node_type[other]) == TY_OPT) {
		TypeId pt = node_type[other];
		if (!eq) error_at(NT(n), "two optionals cannot be compared with %s: take both values out first, with if let", op);
		else if (types.v[pt].a != inner) error_at(NT(n), "cannot compare %s with %s", type_str(ta), type_str(node_type[b]));
		else error_at(NT(n), "two %s cannot be compared with %s, as %s", type_str(ot), op, opt_no_eq(inner));
		return;
	}
	u32 eq_fn;
	if (eq && opt_payload_eq(inner, &eq_fn)) {   /* the value is of another type */
		error_at(NT(n), "%s compares with none or with some(v) of type %s, not with %s", type_str(ot), type_str(inner), type_str(node_type[other]));
		return;
	}
	const char *value = NK(other) == N_TYPEREF && !in_some ? type_str(node_type[other]) : node_str(other, in_some, "x");   /* Kind.Heavy: its type reads the same */
	if (eq) {
		error_at(NT(n), "%s compares with %s only with none, as %s: write if let value = %s and value %s %s", type_str(ot), op,
			opt_no_eq(inner), arg_text(opt), op, value);
		return;
	}
	const char *flip = left ? op : tok_name(NX(n) == T_LT ? T_GT : NX(n) == T_GT ? T_LT : NX(n) == T_LE ? T_GE : T_LE);
	error_at(NT(n), "%s cannot be compared with %s: write if let value = %s and value %s %s", type_str(ot), op, arg_text(opt), flip, value);
}

/* the type a literal on the other side of a comparison takes: a number's, or the number inside a ?T */
static TypeId cmp_hint(TypeId t) {
	if (TK(t) == TY_OPT) t = types.v[t].a;
	return type_is_num(t) ? t : NONE;
}

static TypeId check_bin(u32 n, TypeId exp) {
	int op = NX(n);
	u32 a = NA(n), b = NB(n);
	switch (op) {
	case T_AND: case T_OR:
		lint_cmp_run(n);
		check_value(a, TYPE_BOOL, MV_BORROW);
		check_value(b, TYPE_BOOL, MV_BORROW);
		return set_type(n, TYPE_BOOL);
	case T_DOTDOT: case T_DOTDOTEQ:
		error_at(NT(n), "a range is only valid in for: for i in a..b");
		check_expr(a, NONE); check_expr(b, NONE);
		return set_type(n, TYPE_BAD);
	case T_EQEQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE: {
		TypeId ta, tb;
		if (is_lit(a) && !is_lit(b)) { tb = check_operand(b, NONE); ta = check_operand(a, cmp_hint(tb)); }
		else {
			ta = check_operand(a, NONE);
			if (op == T_EQEQ || op == T_NE) lint_eq_as_str(a, b);
			/* a Str compares by itself, which also lets the right side be a ?Str */
			if (op_overloadable(ta) && TK(ta) != TY_STR) {
				enum HookKind fn = binary_hook(op);
				if (std_impl(fn, ta) != NONE) {
					TypeId t = bin_by_call(n, fn, exp);
					if (op == T_EQEQ || op == T_NE) lint_eq_as_str(b, a);
					return t;
				}
			}
			tb = check_operand(b, cmp_hint(ta));
		}
		int none_cmp = (TK(ta) == TY_NONE_LIT && TK(tb) == TY_OPT) ||
			(TK(tb) == TY_NONE_LIT && TK(ta) == TY_OPT);
		TypeId t;
		if (!none_cmp && (TK(ta) == TY_OPT || TK(tb) == TY_OPT) && TK(ta) != TY_BAD && TK(tb) != TY_BAD) {
			/* ?<error>: reported already, no second error */
			if (!type_has_bad(ta) && !type_has_bad(tb) && !opt_compare_ok(n, a, ta, b, tb)) opt_compare_say(n, a, ta, b);
			return set_type(n, TYPE_BOOL);
		}
		if (type_is_num(ta) && type_is_num(tb)) t = arith_unify(a, ta, b, tb, NT(n));
		else { unify_compare = 1; t = unify_branches(a, ta, b, tb, NT(n)); unify_compare = 0; }
		Type *ty = &types.v[t];
		int eq = op == T_EQEQ || op == T_NE;
		if (eq) lint_eq_as_str(b, a);
		if (ty->kind == TY_BAD) {}
		else if (type_is_num(t)) {}
		else if (eq && none_cmp) {}
		else if (ty->kind == TY_STR) {}
		else if (eq && (ty->kind == TY_BOOL || ty->kind == TY_PTR || ty->kind == TY_FNPTR || type_payloadless(t))) {}
		else if (eq && ty->kind == TY_ENUM && (bare_variant(ta) || bare_variant(tb))) {}   /* x == Act.Quit: the tags alone */
		else if (op_overloadable(t) && op_is_private(binary_hook(op), t))
			error_at(NT(n), "%s has no %s here: its #impl(op::%s) is not pub, and this is another module", type_str(t), tok_name(op), hook_names[binary_hook(op)]);
		else if (eq && ty->kind == TY_ENUM)
			error_at(NT(n), "%s has payloads, so no %s: test the variant with if x as %s.Name, or add #impl(op::eq)", type_str(t), tok_name(op), type_str(t));
		else if (op_overloadable(t)) error_at(NT(n), "%s has no %s, add #impl(op::%s)", type_str(t), tok_name(op), hook_names[binary_hook(op)]);
		else error_at(NT(n), "%s cannot be compared with %s", type_str(t), tok_name(op));
		return set_type(n, TYPE_BOOL);
	}
	case T_SHL: case T_SHR: {
		/* the left operand decides the type; the count is any integer */
		TypeId t = check_value(a, lit_target(exp), MV_BORROW);
		TypeId ct = check_value(b, NONE, MV_BORROW);
		if (!type_is_int(t) && TK(t) != TY_BAD) error_at(NT(n), "%s needs integers, not %s", tok_name(op), type_str(t));
		if (!type_is_int(ct) && TK(ct) != TY_BAD) error_at(NT(b), "a shift count must be an integer");
		return set_type(n, t);
	}
	default: {
		int bitwise = op == T_AMP || op == T_PIPE || op == T_CARET || op == T_SHL || op == T_SHR;
		TypeId ta = NONE;
		if (!is_untyped(a)) {
			ta = check_operand(a, lit_target(exp));
			if (op_overloadable(ta)) {
				enum HookKind fn = binary_hook(op);
				if (fn != H_COUNT && std_impl(fn, ta) != NONE) return bin_by_call(n, fn, exp);
				if (fn != H_COUNT && op == T_PLUS && (TK(ta) == TY_STR || TK(ta) == TY_STRING))
					error_at(NT(n), "%s has no +: fmt(mut allocator, a, b) joins into a String, mut s.push_str(mut allocator, b) appends", type_str(ta));
				else if (fn != H_COUNT) error_at(NT(n), "%s has no %s, add #impl(op::%s)", type_str(ta), tok_name(op), hook_names[fn]);
				if (fn != H_COUNT) { check_expr(b, NONE); return set_type(n, TYPE_BAD); }
			}
		}
		TypeId t = check_pair(a, ta, b, exp, NT(n));
		if (TK(t) == TY_BAD) return set_type(n, t);
		if (bitwise && !type_is_int(t)) error_at(NT(n), "%s needs integers, not %s", tok_name(op), type_str(t));
		else if (!bitwise && !type_is_num(t)) error_at(NT(n), "%s needs numbers, not %s", tok_name(op), type_str(t));
		if (op == T_PERCENT && type_is_float(t)) error_at(NT(n), "%% needs integers, use fmod");
		return set_type(n, t);
	}
	}
}

/* Why a place with no own path cannot be consumed: walk direct field steps (stopping before a
   pointer dereference) to see whether the root is a borrowed binding, a global, or a narrowed local. */
static COLD void consume_refused(u32 in, u32 tok, int ret) {
	u32 root = in;
	while (NK(root) == N_FIELDX && !(node_cfl[root] & C_AUTODEREF)) root = NA(root);
	u32 d = NK(root) == N_IDENT ? node_ref[root] : NONE;
	if (d != NONE && (decls.v[d].flags & DF_BORROW))
		error_at(tok, "%s is borrowed here and cannot be consumed; match with own", str_of(decls.v[d].name));
	else if (d != NONE && decls.v[d].kind == D_STATIC)
		error_at(tok, "a global cannot be consumed");
	else if (node_cfl[root] & C_NARROW) {
		if (d != NONE) error_at(tok, "cannot consume %s in a borrowing match, write if own %s as",
			node_str(in, 0, "this"), str_of(decls.v[d].name));
		else error_at(tok, "cannot consume a narrowed view; match with own");
	} else if (ret)
		error_at(tok, "cannot move this own value out, use replace or pop");
	else
		error_at(tok, "cannot consume through *mut, use replace, pop or swap_remove");
}

/* ---- check_expr: one case per node kind ---- */

static TypeId check_expr(u32 n, TypeId exp) {
	sema_tables_grow();
	int k = NK(n);
	if (k != N_FIELDX && k != N_INDEX && k != N_DEREF) write_ctx = 0;
	if ((node_cfl[n] & C_CHECKED) && (k == N_CALL || k == N_DOTCALL || k == N_ARRAYLIT || k == N_FIXEDLIT || k == N_ANONLIT ||
		k == N_IF || k == N_MATCH || k == N_ORELSE || k == N_CAST || k == N_IS || k == N_UNSAFE || k == N_ALLOC || k == N_BIN))
		return node_type[n];
	int sup = suppress_use;
	if (k != N_IDENT && k != N_FIELDX && k != N_INDEX && k != N_DEREF) suppress_use = 0;
	TypeId t = TYPE_BAD;
	switch (k) {
	case N_INT: t = check_int_lit(n, exp, 0); break;
	case N_FLOAT: {
		TypeId lt = lit_target(exp);
		t = set_type(n, lt != NONE && type_is_float(lt) ? lt : TYPE_F64);
		double d; memcpy(&d, &nums.v[NA(n)], 8);
		if (!float_fits(d, t)) { char b[32]; snprintf(b, sizeof b, "%g", d); error_at(NT(n), "%s does not fit %s", b, type_str(t)); }
		break;
	}
	case N_CHAR: t = set_type(n, TYPE_U8); break;
	case N_STR: t = set_type(n, TYPE_STR); break;
	case N_EMBED: t = set_type(n, type_slice(TYPE_U8, 0)); type_seed_fields(t); break;   /* bytes, not text: Str.from_bytes makes a Str */
	case N_BOOL: t = set_type(n, TYPE_BOOL); break;
	case N_NONE: t = set_type(n, exp != NONE && TK(exp) == TY_OPT ? exp : TYPE_NONELIT); break;
	case N_IDENT: t = check_ident(n, exp); break;
	case N_QUAL: {
		u32 m = lookup_import(cur_mod, NA(n), NT(n));
		if (m == NONE) { t = set_type(n, TYPE_BAD); break; }
		u32 d = module_lookup(m, NB(n));
		if (d != NONE && (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN)) {
			if (shared_value(n, d)) { t = TYPE_BAD; break; }
			visible(d, NT(n)); t = fn_value(n, d, exp); break;
		}
		if (d == NONE || decls.v[d].kind != D_STATIC) { error_at(NT(n), "%s has no global %s", str_of(NA(n)), str_of(NB(n))); t = set_type(n, TYPE_BAD); break; }
		visible(d, NT(n));
		t = static_use(n, d, exp);
		break;
	}
	case N_FIELDX:
		/* text::Pos.make with no call: the address of the function declared on the type, as a plain fn's name is */
		if (NK(NA(n)) == N_TYPEREF && str_of(TOKSTR(NT(n)))[0] >= 'a' && str_of(TOKSTR(NT(n)))[0] <= 'z') {
			TypeId ty = resolve_type_name(NA(NA(n)), 1);
			u32 td = ty < types.n && TK(ty) != TY_BAD ? types.v[ty].decl : NONE;
			u32 d = NONE;
			if (td != NONE) {
				char key[512];
				snprintf(key, sizeof key, "%s.%s", str_of(decls.v[td].name), str_of(TOKSTR(NT(n))));
				d = module_lookup(decls.v[td].mod, intern_c(key));
				/* App.destroy: the destroy whose first parameter is an App, in this module or in App's */
				if (d == NONE) {
					StrId fk = op_key(TOKSTR(NT(n)), decls.v[td].name);
					d = module_lookup(cur_mod, fk);
					if (d == NONE) d = module_lookup(decls.v[td].mod, fk);
				}
			}
			if (d != NONE && decls.v[d].kind == D_FN) {
				visible(d, NT(n));
				NK(n) = N_IDENT; nodes.v[n].a = decls.v[d].name;   /* from here on a name of the function, for gen and the language server */
				t = fn_value(n, d, exp);
				break;
			}
		}
		t = check_field(n);
		break;
	case N_INDEX: t = check_index(n); break;
	case N_DEREF: {
		TypeId pt = check_expr(NA(n), NONE);
		if (TK(pt) != TY_PTR) {
			if (TK(pt) != TY_BAD) error_at(NT(n), "%s is not a pointer", type_str(pt));
			t = set_type(n, TYPE_BAD); break;
		}
		t = types.v[pt].a;
		if (!types.v[pt].b || (node_cfl[NA(n)] & C_RO)) { node_cfl[n] |= C_RO; t = type_strip_mut(t); }
		t = set_type(n, t);
		break;
	}
	case N_ADDR: {
		u32 in = NA(n);
		int m = (NF(n) & F_MUT) != 0, marked = (NF(n) & F_UNSAFEFN) != 0;
		write_ctx = m;
		int gsave = global_ok;
		global_ok = marked || gsave;
		TypeId it = check_expr(in, NONE);
		global_ok = gsave;
		write_ctx = 0;
		u32 g = m && is_place(in) ? global_root(in) : NONE;
		if (marked && g == NONE) error_at(NT(n), "#unsafe &mut marks a write to a global let mut");
		if (!marked && g != NONE && (NF(n) & F_RECVMUT))
			error_code_at(NT(n), DCODE_GLOBAL_NEEDS_UNSAFE, NONE, "%s is a global: write #unsafe before the mut, #unsafe mut %s.f(...)",
				str_of(decls.v[g].name), str_of(decls.v[g].name));
		else if (!marked && g != NONE && !(node_cfl[n] & C_USERIDX)) error_at(NT(n), "%s is a global, write #unsafe &mut", str_of(decls.v[g].name));
		else if (!marked && g != NONE) error_at(NT(n), "%s is a global, write #unsafe set", str_of(decls.v[g].name));
		else if (!is_place(in)) {
			if (m) error_at(NT(n), "cannot take &mut of a temporary");
			node_cfl[n] |= C_TEMP;
			if (type_is_own(it) && reach) error_at(NT(n), "result not consumed");
		} else if (m && !writable(in)) {
			/* an &mut the checker wrote for x[i] or for mut: say it as set does */
			int made = (node_cfl[n] & C_USERIDX) != 0;
			if (loop_copy_place(in)) loop_copy_error(NT(n), in, made ? "this write" : "a write through this &mut");
			else if (NK(in) == N_IDENT && slice_param_hint(node_ref[in]))
				error_at(NT(n), "%s is read-only: declare it %s to write its elements", str_of(NA(in)), slice_param_hint(node_ref[in]));
			else if (NK(in) == N_IDENT && decls.v[node_ref[in]].kind == D_PARAM)
				error_at(NT(n), made ? "%s is a parameter; parameters are read-only: take %s" :
					"cannot take &mut of %s: parameters are read-only; take %s and pass it on",
					str_of(NA(in)), param_mut_hint(node_ref[in]));
			else if (NK(in) == N_IDENT)
				error_code_at(NT(n), DCODE_NOT_LET_MUT, NA(in), made ? "%s is not let mut: declare it let mut" :
					"cannot take &mut of %s: it is not let mut; declare it let mut", str_of(NA(in)));
			else error_at(NT(n), made ? "read-only place" : "cannot take &mut of a read-only place");
		}
		/* the &mut of x[i] on a user type (C_USERIDX) writes an element */
		else if (m && loops.n && n != lends_elements && !(node_cfl[n] & C_USERIDX))
			check_source_change(in, CHANGE_LEND, NT(n));
		if (NK(in) == N_IDENT && node_ref[in] != NONE && decls.v[node_ref[in]].kind == D_STATIC) {}
		t = set_type(n, type_ptr(it, m));
		break;
	}
	case N_MARK: {
		if (NX(n) == MARK_MUT) {
			error_at(NT(n), "mut marks a pointer argument: f(mut p)");
			t = set_type(n, check_expr(NA(n), exp));
			break;
		}
		u32 in = NA(n), call = in;
		while (NK(call) == N_ALLOC || NK(call) == N_UNSAFE) call = NA(call);
		/* own x.f(): the node is the call now */
		if (NK(call) == N_DOTCALL && own_recv(call, NT(n))) { nodes.v[n] = nodes.v[in]; t = check_expr(n, exp); break; }
		TypeId it = check_expr(in, exp);
		if (reach && type_is_own(it)) {
			int ex; u32 p = place_path(in, &ex);
			if (p != NONE && ex) path_consume(p, NT(n));
			else if (p != NONE) error_at(NT(n), "cannot consume a part of %s that is not own", path_name(p));
			else if (is_place(in)) consume_refused(in, NT(n), 0);
		} else if (reach && TK(it) != TY_BAD && inst_ctx == NONE && NT(n) != plain_own_said && !(exp != NONE && type_is_own(exp)))
			error_at(NT(n), "%s is plain, nothing changes hands: drop the own", type_str(it));   /* own Stream.Taken where an own Stream goes is fine */
		t = set_type(n, it);
		if (node_cfl[in] & C_CONV) { t = conv_of(in); node_type[n] = t; }
		break;
	}
	case N_UN: {
		int op = NX(n);
		if (fold_const(n, exp, &t)) break;
		if (op == T_MINUS) {
			if (NK(NA(n)) == N_INT) {
				t = check_int_lit(NA(n), exp, 1);
				if (!type_is_signed(t)) error_at(NT(n), "-%llu does not fit %s", (unsigned long long)nums.v[NA(NA(n))], type_str(t));
			}
			else t = check_value(NA(n), lit_target(exp), MV_BORROW);
			if (op_overloadable(t)) {
				/* -v on a struct is op::neg(v) */
				if (std_impl(H_NEG, t) == NONE) { error_at(NT(n), "%s has no -, add #impl(op::neg)", type_str(t)); t = TYPE_BAD; }
				else {
					u32 rec = extra.n; vpush(extra, 0);
					NK(n) = N_DOTCALL; NX(n) = H_NEG; NT(n) = synth_tok(NT(n), hook_names[H_NEG]); NB(n) = rec;
					node_cfl[n] |= C_USERIDX;
					t = check_expr(n, exp);
					break;
				}
			}
			if (!type_is_num(t) && TK(t) != TY_BAD) error_at(NT(n), "- needs a number");
			else if (type_is_int(t) && !type_is_signed(t) && NK(NA(n)) != N_INT)
			error_at(NT(n), "- needs a signed number, not %s; write wrapping_sub(0, x)", type_str(t));
		} else if (op == T_NOT) { check_value(NA(n), TYPE_BOOL, MV_BORROW); t = TYPE_BOOL; }
		else { t = check_value(NA(n), lit_target(exp), MV_BORROW); if (!type_is_int(t) && TK(t) != TY_BAD) error_at(NT(n), "~ needs an integer"); }
		t = set_type(n, t);
		break;
	}
	case N_BIN: if (!fold_const(n, exp, &t)) t = check_bin(n, exp); break;
	case N_CALL: case N_DOTCALL: t = check_call(n, exp); break;
	case N_TYPEREF: {
		TypeId save_hint = generic_hint;
		if (exp != NONE) generic_hint = TK(exp) == TY_OPT ? types.v[exp].a : exp;
		TypeId ty = resolve_type_name(NA(n), 1);
		generic_hint = save_hint;
		Type *tt = &types.v[ty];
		if (tt->kind == TY_STRUCT) type_layout(ty, NT(n));
		if (tt->kind == TY_BAD) t = TYPE_BAD;
		else if (tt->kind == TY_STRUCT && types.v[ty].count == 0) t = ty;
		else { error_at(NT(n), "%s is a type; build a value with %s(...)", type_str(ty), type_str_bare(ty)); t = TYPE_BAD; }
		t = set_type(n, t);
		break;
	}
	case N_IF: t = check_if(n, exp, 1); break;
	case N_IFAS: t = check_ifas_v(n, exp, 1); break;
	case N_IFLET: t = check_iflet_v(n, exp, 1); break;
	case N_MATCH: t = check_match(n, exp, 1); break;
	case N_ORELSE: t = check_orelse(n, exp); break;
	case N_ARRAYLIT: t = check_arraylit(n, exp); break;
	case N_FIXEDLIT: t = check_fixedlit(n); lint_fixed_list(n, exp); break;
	case N_ANONLIT: t = check_anonlit(n, exp); break;
	case N_CAST: t = check_cast(n); break;
	case N_IS: t = check_is(n); break;
	case N_CALLER_LOCATION:
		if (!checking_default) error_at(NT(n), "#caller_location is a parameter default: loc: SourceCodeLocation = #caller_location");
		t = set_type(n, sourceloc_type); break;
	case N_SIZEOF: {
		TypeId sized_type = resolve_type(NA(n));
		if (NX(n) == 1) node_aux[n] = typeid_of(sized_type);   /* #typeid(T): a number per type, in the instance's types for a generic */
		else if (NX(n) == 2) node_aux[n] = enum_count_of(sized_type, NT(n));
		else { type_layout(sized_type, NT(n)); node_aux[n] = types.v[sized_type].size; }
		t = set_type(n, TYPE_INT);
		break;
	}
	case N_ALLOC: {
		u32 in = NA(n), call = in;
		while (NK(call) == N_UNSAFE) call = NA(call);
		if (NK(call) != N_CALL && NK(call) != N_DOTCALL) error_at(NT(n), "#alloc marks a function call");
		else node_cfl[call] |= C_ALLOC_CALL;
		t = set_type(n, check_expr(in, exp));
		break;
	}
	case N_UNSAFE: {
		u32 expr = NA(n), in = expr;
		while (NK(in) == N_ALLOC) in = NA(in);
		if (NK(in) != N_CALL && NK(in) != N_DOTCALL) { error_at(NT(n), "#unsafe marks a call to an extern"); t = check_expr(in, exp); break; }
		u32 recv = (NF(n) & F_RECVMUT) ? NA(in) : NONE;
		if (recv != NONE) NF(recv) |= F_UNSAFEFN;
		in_unsafe = 1;
		t = check_expr(expr, exp);
		if (in_unsafe) { in_unsafe = 0; }
		if (recv != NONE && NK(recv) == N_ADDR && (NF(recv) & F_UNSAFEFN)) { t = set_type(n, t); break; }
		int is_forget = (node_cfl[in] & C_BUILTIN) && bi_is_marked((int)node_ref[in]);
		int user = node_ref[in] != NONE && !(node_cfl[in] & C_BUILTIN) &&
		(decls.v[node_ref[in]].kind == D_EXTERN || (decls.v[node_ref[in]].kind == D_FN && sigs.v[decls.v[node_ref[in]].aux].is_unsafe));
		/* a call through a *#unsafe fn: a local, a field (obj.cb(x) became a call of an N_FIELDX) or any value */
		TypeId callee_t = (node_cfl[in] & C_FNCALL) && NK(in) == N_CALL ? node_type[NA(in)] : NONE;
		int fnptr_unsafe = callee_t != NONE && TK(callee_t) == TY_FNPTR && (types.v[callee_t].flags & TF_UNSAFE);
		if (!is_forget && !user && !fnptr_unsafe) error_at(NT(n), "#unsafe marks a call to an extern, an #unsafe fn, a *#unsafe fn, forget or an unsafe mem:: function");
		t = set_type(n, t);
		break;
	}
	case N_BLOCKEXPR:   /* not handed to a #block parameter: a block expression, run on the spot, its last expression the value */
		if (extra.v[NA(n)]) { error_at(NT(n), "a block with parameters is only an argument to a #block parameter"); t = set_type(n, TYPE_BAD); break; }
		{
			int ne = n_errors;
			t = check_block_value(extra.v[NA(n) + 1], exp);
			if (n_errors != ne && exp != NONE) t = exp;   /* the block said what is wrong, the let need not say it again */
			t = set_type(n, t);
		}
		break;
	case N_NAMED: error_at(NT(n), "a named argument outside a call"); t = check_expr(NA(n), exp); break;
	case N_VSWITCH: error_at(NT(n), "x == { cases } goes after if: if x == { 1 => ... else => ... }"); t = set_type(n, TYPE_BAD); break;
	default: error_at(NT(n), "expected an expression"); t = set_type(n, TYPE_BAD); break;
	}
	suppress_use = sup;
	node_cfl[n] |= C_CHECKED;
	if (UNLIKELY(NF(n) & F_DUMP)) dump_flagged(n, t);
	return t;
}

/* own x.f(): when f takes its receiver by own the mark is x's, (own x).f(); otherwise it is the result's, g(own x.make()).
   The function is found the way the call finds it; a type's constructor, own Stream.Plain(c), keeps its mark.
   A generic x: T is own when the receiver is: the mark follows T */
static int own_recv(u32 call, u32 tok) {
	u32 r = NA(call);
	if (NK(r) == N_TYPEREF || NK(r) == N_MARK || NK(r) == N_ADDR) return 0;
	TypeId rt = recv_type_peek(r);
	if (TK(rt) == TY_BAD) return 0;
	u32 d = lookup_for_call(call, TOKSTR(NT(call)), rt);
	if (d == NONE || decls.v[d].kind != D_FN) return 0;
	int own; TypeId pt;
	if (decls.v[d].flags & DF_GENERIC) {
		/* no signature until it is instantiated: the first parameter as declared, its type parameters placeholders */
		u32 rec = NA(decls.v[d].node);
		if (!extra.v[rec + 1]) return 0;
		u32 p = extra.v[extra.v[rec]];
		TEnv save = tenv; u32 save_mod = cur_mod; TypeId ph[16];
		cur_mod = decls.v[d].mod;
		placeholders(d, ph); tenv_set(decl_tparams(d, NULL), ph);
		err_peeking++;
		pt = resolve_type(NA(p));
		err_peeking--;
		tenv = save; cur_mod = save_mod;
		own = (NF(p) & F_OWN) != 0;
	} else {
		Sig *s = &sigs.v[decls.v[d].aux];
		if (!s->np) return 0;
		pt = sparams.v[s->pstart].type;
		own = sparams.v[s->pstart].own;
	}
	/* x: T takes what T is: the receiver */
	if (!own && TK(pt) != TY_BAD) own = type_is_own(pt) || (TK(pt) == TY_TPARAM && type_is_own(rt));
	if (!own) return 0;
	u32 m = mk_node(N_MARK, 0, MARK_OWN, tok, r, 0);   /* mk_node may move nodes.v */
	nodes.v[call].a = m;
	return 1;
}

static TypeId check_value(u32 n, TypeId exp, int mv) {
	u32 dn = dump_ctx_node; TypeId de = dump_ctx_exp; int dm = dump_ctx_mv;
	dump_ctx_node = n; dump_ctx_exp = exp; dump_ctx_mv = mv;
	TypeId t = check_expr(n, exp);
	dump_ctx_node = dn; dump_ctx_exp = de; dump_ctx_mv = dm;
	u32 val_node = NK(n) == N_MARK ? NA(n) : n;
	if (reach && type_is_nocopy(t) && is_place(val_node) && !is_dump(n)) {
		error_at(NT(n), "%s cannot be copied: share it by pointer (&...)", type_str(t));
	} else if (reach && type_is_own(t) && NK(n) != N_MARK && !is_dump(n)) {
		if (is_place(n)) {
			if (mv == MV_MOVE) {
				const char *nm = NK(n) == N_IDENT ? str_of(NA(n)) : "x";
				error_at(NT(n), "%s is own, write own %s", type_str_bare(t), nm);
			} else if (mv == MV_RET) {
				int ex; u32 p = place_path(n, &ex);
				if (p != NONE && ex) path_consume(p, NT(n));
				else if (p != NONE) error_at(NT(n), "cannot consume a part of %s that is not own", path_name(p));
				else consume_refused(n, NT(n), 1);
			}
		} else if (mv == MV_BORROW && NK(n) != N_IF && NK(n) != N_MATCH && NK(n) != N_ORELSE) {
			error_at(NT(n), "result not consumed");
		}
	}
	if (exp != NONE && TK(t) != TY_NEVER) {
		if (coerce(n, t, exp, NT(n))) return exp;
	}
	return t;
}
