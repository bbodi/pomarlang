/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Functions, statics, the program
 * ====================================================================== */

/* ---- check_fn ---- */
static void reset_fn_state(void) {
	locals.n = 0; scope_marks.n = 0; paths.n = 0; consumed_bits.n = 0; snaps.n = 0; loops.n = 0; narrows.n = 0; narrowed_mut.n = 0; kept_ptrs.n = 0;
	vpush(consumed_bits, 0);
	reach = 1; suppress_use = 0; in_unsafe = 0;
}

/* lazy std: a body the parser skipped is parsed at its first check; its nodes land in this function's span */
static void ensure_body(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 3] != NONE || (decls.v[d].flags & DF_BUILTIN) || !mods.v[decls.v[d].mod].is_std) return;
	u32 tok = extra.v[rec + 4];
	if (tok == NONE) return;
	extra.v[rec + 4] = NONE;
	u32 grec = NONE, gft;
	if (!generic_params(decls.v[d].node, &grec, &gft)) grec = NONE;
	parse_set_bits(grec);   /* a generic's body names its mutability parameters */
	u32 first = nodes.n;
	ZONE("parse std body", str_of(decls.v[d].name));
	u32 b = parse_lazy_body(tok);
	ZONE_END();
	extra.v[rec + 3] = b; extra.v[rec + 4] = first;   /* extra may have moved: index again */
	sema_tables_grow();
	Inst *made = decls.v[d].flags & DF_INSTANCE ? fn_inst_of(d) : NULL;
	if (made) bind_marks(first, nodes.n - 1, decl_tparams(made->decl, NULL), made->args);
}

/* a signature's defaults, checked once in an empty function */
static void check_defaults(u32 s) {
	checking_default = 1;
	for (u32 i = 0; i < sigs.v[s].np; i++) {
		SigParam *sp = &sparams.v[sigs.v[s].pstart + i];
		if (sp->def == NONE) continue;
		cur_mod = decls.v[sigs.v[s].decl].mod;
		reset_fn_state(); fsig = NULL; fret = TYPE_NOTHING;
		check_value(sp->def, sp->type, MV_BORROW);
	}
	checking_default = 0;
}

/* the if or match that ends a body; a value match whose value is bound first is lowered into a block, let then if */
static u32 tail_if(u32 last) {
	if (last != NONE && NK(last) == N_BLOCK && NB(last) == 2) {
		u32 bind = extra.v[NA(last)];
		if (NK(bind) == N_LET && str_of(TOKSTR(NT(bind)))[0] == '#') last = extra.v[NA(last) + 1];
	}
	if (last == NONE) return NONE;
	int k = NK(last);
	return k == N_IF || k == N_MATCH || k == N_IFAS || k == N_IFLET ? last : NONE;
}

static void check_fn(u32 d) {
	err_peek_forget();
	cur_fn = d;
	fn_errors_before = n_errors;
	ensure_body(d);
	if (extra.v[NA(decls.v[d].node) + 3] == NONE) return;   /* no body: a #builtin fn cut short, after its parse error */
	/* decls grows while locals are declared: never keep a Decl pointer across that */
	cur_mod = decls.v[d].mod;
	fsig_id = decls.v[d].aux;
	fsig = &sigs.v[fsig_id];
	fret = fsig->ret;
	reset_fn_state();
	fsig->local_first = decls.n;
	scope_push();
	for (u32 i = 0; i < fsig->np; i++) {
		SigParam *sp = &sparams.v[fsig->pstart + i];
		TypeId pt = sp->type;
		int fl;
		if (TK(pt) == TY_BLOCK) fl = 0;
		else if (type_is_own(pt)) fl = DF_MUT | DF_OWNPARAM;
		else if (TK(pt) == TY_PTR) fl = sp->mut ? 0 : DF_RO;
		else if (sp->mut) fl = DF_MUT;   /* mut x: T is the callee's writable copy */
		else fl = DF_RO;
		u32 pd = declare_local(D_PARAM, sp->name, pt, sp->tok, fl);
		sparams.v[fsig->pstart + i].decl = pd;
		fsig = &sigs.v[fsig_id];
	}
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	/* Nothing | E: the end succeeds */
	int gives_value = fret != TYPE_NOTHING && TK(fret) != TY_BAD && !type_void_result(fret);
	u32 last = NB(body) ? extra.v[NA(body) + NB(body) - 1] : NONE;
	u32 tail = gives_value && fret != TYPE_NEVER ? tail_if(last) : NONE;
	u32 tail_expr = gives_value && fret != TYPE_NEVER && last != NONE && NK(last) == N_EXPRSTMT ? last : NONE;
	fn_tail_if = tail;
	fn_tail_expr = tail_expr;
	check_block(body);
	fn_tail_if = NONE;
	fn_tail_expr = NONE;
	narrow_mut_check();
	fsig = &sigs.v[fsig_id];
	if (reach && gives_value) {
		if (fret == TYPE_NEVER) error_at(NT(body), "%s returns Never but its end is reachable", str_of(decls.v[d].name));
		else if (last != NONE && NK(last) == N_EXPRSTMT && node_type[NA(last)] != TYPE_NOTHING &&
			node_type[NA(last)] != TYPE_NEVER && TK(node_type[NA(last)]) != TY_BAD)
			error_at(NT(last), "missing return at the end of %s: the last expression is not returned, write return %s",
			str_of(decls.v[d].name), node_str(last, 1, "it"));
		else if (tail != NONE && tail_is_value(tail))
			error_at(NT(tail), "missing return at the end of %s: the if at the end is not returned, write return if ...",
			str_of(decls.v[d].name));
		else error_at(NT(body), "missing return at the end of %s", str_of(decls.v[d].name));
	}
	scope_pop(NT(body));
	fsig = &sigs.v[fsig_id];
	fsig->local_end = decls.n;
	fsig = NULL;
}

/* ---- statics ---- */

/* ---- a global's initializer is a compile-time constant ----
   A global is data in the object file: no code runs before main. static_is_const accepts what gen's
   constant_bytes_env lays out as bytes, form for form: change the two together. It runs once every body is
   checked (check_static_consts), because it reads the bodies of the functions an initializer calls. */

/* the parameters and lets of the function being walked: a name bound here is a known value */
typedef struct { u32 decl[32]; int n; } ConstCheckEnv;
static u8 *static_bad; static u32 static_bad_n;   /* per decl: checking the initializer gave an error already */

static int const_scalar(TypeId t) { return t != NONE && (type_is_num(t) || t == TYPE_BOOL); }
static TypeId const_vtype(u32 n) { return (node_cfl[n] & C_CONV) ? conv_of(n) : node_type[n]; }

/* gen's convert_const_bytes turns a constant of type from into one of type to */
int const_conv_ok(TypeId from, TypeId to) {
	if (from == to) return 1;
	if (from == NONE || to == NONE || from >= types.n || to >= types.n) return 0;
	Type *f = &types.v[from], *t = &types.v[to];
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) return 1;
	if ((f->kind == TY_PTR && t->kind == TY_PTR) || (f->kind == TY_FNPTR && t->kind == TY_FNPTR)) return 1;
	if ((f->flags & TF_VARIANT) && f->a == to) return 1;
	if (t->kind == TY_ERRSET && type_is_error(from)) return 1;
	if (t->kind == TY_OPT && f->kind == TY_OPT) return type_is_error(f->a) ? const_conv_ok(f->a, t->a) : 1;
	if (t->kind == TY_OPT) return f->kind == TY_NONE_LIT || const_conv_ok(from, t->a);
	if (t->kind == TY_RESULT && f->kind == TY_RESULT) return const_conv_ok(f->b, t->b);
	if (t->kind == TY_RESULT) return const_conv_ok(from, type_is_error(from) ? t->b : t->a);
	if (f->kind == TY_STRING && t->kind == TY_STR) return 1;
	return (f->kind == TY_ARRAY || f->kind == TY_SLICE || f->kind == TY_FIXED) && t->kind == TY_SLICE;
}

#define NOT_CONST(n_) do { *bad = (n_); return 0; } while (0)
static int const_node(u32 n, ConstCheckEnv *env, int depth, u32 *bad);
static int const_block(u32 b, ConstCheckEnv *env, int depth, u32 *bad);
/* n as the value its context takes: the node, then its conversion */
static int static_is_const(u32 n, ConstCheckEnv *env, int depth, u32 *bad) {
	if (n == NONE || NK(n) == N_NONE) return 1;
	if (node_type[n] == NONE || node_type[n] >= types.n) NOT_CONST(n);
	if ((node_cfl[n] & C_CONV) && !const_conv_ok(node_type[n], conv_of(n))) NOT_CONST(n);
	return const_node(n, env, depth, bad);
}
/* an arm of a value if: an expression, or a block that is one expression */
static int const_arm(u32 arm, ConstCheckEnv *env, int depth, u32 *bad, u32 at) {
	if (arm == NONE) NOT_CONST(at);
	if (NK(arm) == N_BLOCK) {
		if (NB(arm) != 1 || NK(extra.v[NA(arm)]) != N_EXPRSTMT) NOT_CONST(arm);
		return static_is_const(NA(extra.v[NA(arm)]), env, depth, bad);
	}
	return static_is_const(arm, env, depth, bad);
}
/* #cast, #bitcast, u8(x), Color(n): the pairs gen converts */
static int const_cast_ok(u32 n) {
	TypeId from = const_vtype(NB(n)), to = node_type[n];
	if (from == NONE || from >= types.n) return 0;
	int fk = TK(from), tk = TK(to), fp = fk == TY_PTR || fk == TY_FNPTR, tp = tk == TY_PTR || tk == TY_FNPTR;
	if (NX(n) == CAST_TAG) return 0;
	if (from != to && safe_fnptr(to)) return 0;   /* only a function's name makes a safe *fn */
	if (NX(n) == CAST_BITS) return (const_scalar(from) || fp) && (const_scalar(to) || tp);
	if (NX(n) == CAST_VARIANT) return type_is_int(from) && type_payloadless(to);
	if (from == to) return 1;
	if (const_scalar(from) && const_scalar(to)) return 1;
	if (type_is_int(to) && (type_payloadless(from) || ((types.v[from].flags & TF_VARIANT) && !types.v[from].count))) return 1;
	if (fp && tp) return 1;
	if (tp && type_is_int(from)) return 1;
	return fp && type_is_int(to) && type_bits(to) == 64;
}
/* a call of a plain function: constant arguments, and a body of lets, ifs and returns over constants */
static int const_fn_call(u32 n, ConstCheckEnv *env, int depth, u32 *bad) {
	u32 d = node_ref[n];
	if (d == NONE || d >= decls.n || decls.v[d].kind != D_FN || depth >= 32) NOT_CONST(n);
	if (decls.v[d].flags & (DF_BUILTIN | DF_GENERIC | DF_INLINE)) NOT_CONST(n);
	/* its body was checked: an instance always is by now */
	if (!(decls.v[d].flags & DF_INSTANCE) && !(d < fn_used_n && fn_checked[d])) NOT_CONST(n);
	Sig *s = &sigs.v[decls.v[d].aux];
	u32 rec = node_aux[n], np = s->np, pstart = s->pstart;
	if (s->is_alloc || s->is_extern || s->is_inline || np > 32 || rec == NONE) NOT_CONST(n);
	ConstCheckEnv child; child.n = 0;
	for (u32 i = 0; i < np; i++) {
		SigParam *sp = &sparams.v[pstart + i];
		u32 a = extra.v[rec + i]; TypeId pt = sp->type;
		if (a == NONE || sp->own || TK(pt) == TY_PTR || TK(pt) == TY_BLOCK || TK(pt) == TY_TEXT) NOT_CONST(n);
		if (type_opt_niche(pt) && (NK(a) == N_ADDR || (NK(a) == N_MARK && NX(a) == MARK_MUT))) NOT_CONST(n);
		if (TK(pt) == TY_SLICE && (node_cfl[a] & C_ADDR)) {
			/* an Array, a [N]T or a Str given for a view: the value itself, then the view of it */
			if (node_type[a] == NONE || node_type[a] >= types.n || TK(node_type[a]) == TY_PTR || !const_conv_ok(node_type[a], pt)) NOT_CONST(n);
			if (!const_node(a, env, depth, bad)) { *bad = n; return 0; }
		} else {
			if (!static_is_const(a, env, depth, bad)) { *bad = n; return 0; }
			if (NK(a) != N_NONE && !const_conv_ok(const_vtype(a), pt)) NOT_CONST(n);
		}
		child.decl[child.n++] = sp->decl;
	}
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	if (body == NONE || NK(body) != N_BLOCK || !const_block(body, &child, depth + 1, bad)) NOT_CONST(n);
	return 1;
}
static int const_call(u32 n, ConstCheckEnv *env, int depth, u32 *bad) {
	u32 cfl = node_cfl[n];
	TypeId t = node_type[n];
	if (cfl & C_BUILTIN) {
		u32 rec = node_aux[n];
		if (rec == NONE) NOT_CONST(n);
		u32 na = extra.v[rec]; const u32 *A = &extra.v[rec + 1];
		switch (node_ref[n]) {
		case BI_BUILD_FLAG: return 1;
		case BI_SOME:
			if (na != 1 || TK(t) != TY_OPT || !const_conv_ok(const_vtype(A[0]), types.v[t].a)) NOT_CONST(n);
			return static_is_const(A[0], env, depth, bad);
		case BI_MIN: case BI_MAX: case BI_ABS: case BI_CLAMP: {
			if (!type_is_num(t) || na != (node_ref[n] == BI_ABS ? 1u : node_ref[n] == BI_CLAMP ? 3u : 2u)) NOT_CONST(n);
			for (u32 i = 0; i < na; i++) {
				u32 a = extra.v[rec + 1 + i];   /* read again: a callee's lazy body may have moved extra */
				if (const_vtype(a) != t || !static_is_const(a, env, depth, bad)) NOT_CONST(a);
			}
			return 1;
		}
		case BI_PTR: case BI_LEN: {
			if (na != 1 || node_type[A[0]] == NONE || node_type[A[0]] >= types.n) NOT_CONST(n);
			int k = TK(node_type[A[0]]);
			if (k != TY_ARRAY && k != TY_SLICE && k != TY_STR && k != TY_STRING && !(k == TY_FIXED && node_ref[n] == BI_LEN)) NOT_CONST(n);
			return const_node(A[0], env, depth, bad);
		}
		case BI_FROM_PTR: {
			if (TK(t) != TY_STR || na != 2) NOT_CONST(n);
			u32 a0 = A[0], a1 = A[1];
			if (TK(const_vtype(a0)) != TY_PTR || !type_is_int(const_vtype(a1))) NOT_CONST(n);
			return static_is_const(a0, env, depth, bad) && static_is_const(a1, env, depth, bad);
		}
		}
		NOT_CONST(n);
	}
	if (cfl & (C_FNCALL | C_BLOCKCALL | C_INLINE)) NOT_CONST(n);
	if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE) {   /* a struct or variant literal */
		if (TK(t) != TY_STRUCT || node_aux[n] == NONE) NOT_CONST(n);
		for (u32 i = 0; i < types.v[t].count; i++) {
			u32 a = extra.v[node_aux[n] + i];
			if (a != NONE && !static_is_const(a, env, depth, bad)) return 0;
		}
		return 1;
	}
	return const_fn_call(n, env, depth, bad);
}
static int const_node(u32 n, ConstCheckEnv *env, int depth, u32 *bad) {
	if (n == NONE || NK(n) == N_NONE) return 1;
	u32 cfl = node_cfl[n];
	TypeId t = node_type[n];
	if (t == NONE || t >= types.n) NOT_CONST(n);
	if (cfl & (C_FOLD | C_FNADDR)) return 1;
	switch (NK(n)) {
	case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: case N_STR: case N_EMBED: case N_SIZEOF: return 1;
	case N_UNSAFE: case N_NAMED: case N_MARK: return static_is_const(NA(n), env, depth, bad);
	case N_TYPEREF:
		if (type_payloadless(t) || ((types.v[t].flags & TF_VARIANT) && types.v[t].count == 0)) return 1;
		NOT_CONST(n);
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE || d >= decls.n || (cfl & (C_BUILTIN | C_NARROW))) NOT_CONST(n);
		if (env) for (int i = 0; i < env->n; i++) if (env->decl[i] == d) return 1;
		Decl *dd = &decls.v[d];
		if (dd->kind == D_STATIC && !(dd->flags & DF_MUT) && !(NF(dd->node) & F_DISCARD) && !type_is_nocopy(dd->type)) return 1;
		NOT_CONST(n);
	}
	case N_UN:
		if (!const_scalar(t) || !const_scalar(const_vtype(NA(n)))) NOT_CONST(n);
		return static_is_const(NA(n), env, depth, bad);
	case N_BIN: {
		int op = NX(n);
		if (cfl & C_OPTCMP) NOT_CONST(n);
		if (!(op == T_PLUS || op == T_MINUS || op == T_STAR || op == T_SLASH || op == T_PERCENT || op == T_AMP || op == T_PIPE ||
				op == T_CARET || op == T_SHL || op == T_SHR || op == T_AND || op == T_OR || op == T_EQEQ || op == T_NE ||
				op == T_LT || op == T_LE || op == T_GT || op == T_GE)) NOT_CONST(n);
		if (!const_scalar(t) || !const_scalar(const_vtype(NA(n))) || !const_scalar(const_vtype(NB(n)))) NOT_CONST(n);
		return static_is_const(NA(n), env, depth, bad) && static_is_const(NB(n), env, depth, bad);
	}
	case N_CAST:
		if (!const_cast_ok(n)) NOT_CONST(n);
		return static_is_const(NB(n), env, depth, bad);
	case N_IF: {
		u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
		if (cfl & C_IF_THEN) return const_arm(then, env, depth, bad, n);
		if (cfl & C_IF_ELSE) return const_arm(els, env, depth, bad, n);
		return static_is_const(NA(n), env, depth, bad) && const_arm(then, env, depth, bad, n) && const_arm(els, env, depth, bad, n);
	}
	case N_BLOCK: return const_arm(n, env, depth, bad, n);
	case N_ARRAYLIT:
		if (cfl & C_STATIC_LITERAL) return 1;   /* literal_constant went over it */
		if (TK(t) != TY_ARRAY && TK(t) != TY_SLICE && TK(t) != TY_FIXED) NOT_CONST(n);
		for (u32 i = 0; i < NB(n); i++) if (!static_is_const(extra.v[NA(n) + i], env, depth, bad)) return 0;
		return 1;
	case N_FIXEDLIT: {
		u32 cnt = extra.v[NB(n) + 1];
		for (u32 i = 0; i < cnt; i++) if (!static_is_const(extra.v[NB(n) + 2 + i], env, depth, bad)) return 0;
		return 1;
	}
	case N_ANONLIT:
		if (TK(t) != TY_STRUCT || node_aux[n] == NONE) NOT_CONST(n);
		for (u32 i = 0; i < types.v[t].count; i++) {
			u32 a = extra.v[node_aux[n] + i];
			if (a != NONE && !static_is_const(a, env, depth, bad)) return 0;
		}
		return 1;
	case N_FIELDX: {
		u32 base = NA(n);
		if ((cfl & (C_AUTODEREF | C_NARROW)) || (node_cfl[base] & (C_CONV | C_NARROW))) NOT_CONST(n);
		if (node_type[base] == NONE || node_type[base] >= types.n || TK(node_type[base]) != TY_STRUCT) NOT_CONST(n);
		return const_node(base, env, depth, bad);
	}
	case N_INDEX: {
		u32 base = NA(n);
		if ((cfl & C_USERIDX) || (node_cfl[base] & C_CONV)) NOT_CONST(n);
		if (node_type[base] == NONE || node_type[base] >= types.n || TK(node_type[base]) != TY_FIXED) NOT_CONST(n);
		if (!type_is_int(const_vtype(NB(n)))) NOT_CONST(n);
		return const_node(base, env, depth, bad) && static_is_const(NB(n), env, depth, bad);
	}
	case N_CALL: case N_DOTCALL: return const_call(n, env, depth, bad);
	}
	NOT_CONST(n);
}
static int const_stmt(u32 st, ConstCheckEnv *env, int depth, u32 *bad);
/* an if as a statement: the live arm of one on a build constant, else a constant test and both arms */
static int const_if_stmt(u32 n, ConstCheckEnv *env, int depth, u32 *bad) {
	u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	if (node_cfl[n] & (C_IF_THEN | C_IF_ELSE)) {
		u32 arm = (node_cfl[n] & C_IF_THEN) ? then : els;
		return arm == NONE || const_stmt(arm, env, depth, bad);
	}
	if (!static_is_const(NA(n), env, depth, bad) || !const_stmt(then, env, depth, bad)) return 0;
	return els == NONE || const_stmt(els, env, depth, bad);
}
static int const_stmt(u32 st, ConstCheckEnv *env, int depth, u32 *bad) {
	if (st == NONE) return 1;
	switch (NK(st)) {
	case N_BLOCK: return const_block(st, env, depth, bad);
	case N_LET: {
		if ((NF(st) & (F_MUT | F_OWN | F_DISCARD)) || node_ref[st] == NONE || node_ref[st] >= decls.n || env->n >= 32) NOT_CONST(st);
		if (!static_is_const(NA(st), env, depth, bad)) return 0;
		if (NA(st) != NONE && NK(NA(st)) != N_NONE && !const_conv_ok(const_vtype(NA(st)), decls.v[node_ref[st]].type)) NOT_CONST(st);
		env->decl[env->n++] = node_ref[st];
		return 1;
	}
	case N_EXPRSTMT: {
		u32 e = NA(st);
		if (NK(e) == N_IF) return const_if_stmt(e, env, depth, bad);
		/* a call for its checks alone, such as collections' check_enum[E]() */
		if ((NK(e) == N_CALL || NK(e) == N_DOTCALL) && !(node_cfl[e] & (C_BUILTIN | C_FNCALL | C_BLOCKCALL | C_INLINE)) &&
				node_ref[e] != NONE && node_type[e] == TYPE_NOTHING) return const_fn_call(e, env, depth, bad);
		NOT_CONST(st);
	}
	case N_IF: return const_if_stmt(st, env, depth, bad);
	case N_RETURN: return NA(st) == NONE || static_is_const(NA(st), env, depth, bad);
	}
	NOT_CONST(st);
}
/* the lets of a block end with it */
static int const_block(u32 b, ConstCheckEnv *env, int depth, u32 *bad) {
	int mark = env->n;
	for (u32 i = 0; i < NB(b); i++) if (!const_stmt(extra.v[NA(b) + i], env, depth, bad)) return 0;
	env->n = mark;
	return 1;
}
#undef NOT_CONST

/* every global's initializer, after the last body is checked */
static void check_static_consts(void) {
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_STATIC || !(decls.v[d].flags & DF_CHECKED)) continue;
		u32 n = decls.v[d].node, bad = NONE;
		TypeId dt = decls.v[d].type;
		if ((NF(n) & F_DISCARD) || (d < static_bad_n && static_bad[d]) || dt == NONE || TK(dt) == TY_BAD) continue;
		if (static_is_const(NA(n), NULL, 0, &bad)) continue;
		error_at(NT(bad != NONE ? bad : n), "global %s initializer must be a compile-time constant", str_of(TOKSTR(NT(n))));
	}
	free(static_bad); static_bad = NULL; static_bad_n = 0;
}

static TypeId static_value_type(u32 n) {
	if (NF(n) & F_DISCARD) {
		error_at(NT(n), "let _ is only allowed inside a function: module globals do not run code at startup");
		return TYPE_NOTHING;
	}
	TypeId dt = NB(n) != NONE ? resolve_type(NB(n)) : NONE;
	TypeId t = check_value(NA(n), dt, MV_MOVE);
	if (dt == NONE) { dt = decay(t); if (dt != t) coerce(NA(n), t, dt, NT(n)); }
	if (type_is_own(dt)) error_at(NT(n), "a global cannot be own: nothing could consume it");
	if (TK(dt) == TY_NONE_LIT) { error_at(NT(n), "cannot infer the type of none"); dt = TYPE_BAD; }
	/* a constant list is static data that every use shares: a let mut over it would change it for all of them. [] is not one
	   (check_arraylit): it is the usual start of a global filled or assigned later */
	if ((NF(n) & F_MUT) && (node_cfl[NA(n)] & C_STATIC_LITERAL) && TK(dt) == TY_ARRAY)
		error_at(NT(n), "a constant list is read-only: a global that changes is a fixed [N]T(fill = x), or an Array that starts as [] and is filled in main");
	return dt;
}

static TypeId static_type(u32 d) {
	Decl *dd = &decls.v[d];
	if (dd->flags & DF_CHECKED) return dd->type;
	if (dd->flags & DF_BUSY) { error_at(dd->tok, "global %s depends on itself", str_of(dd->name)); return TYPE_BAD; }
	decls.v[d].flags |= DF_BUSY;
	u32 save_mod = cur_mod; int save_reach = reach; Sig *save_sig = fsig; TypeId save_ret = fret;
	u32 save_locals = locals.n, save_floor = use_floor;
	use_floor = locals.n;   /* the interrupted function's block uses don't reach the initializer */
	cur_mod = dd->mod; reach = 1; fsig = NULL; fret = TYPE_NOTHING;
	u32 n = dd->node, first = nodes.n;   /* the nodes checking it makes are its too (prune_fns) */
	int errors_before = n_errors;
	TypeId dt = static_value_type(n);
	if (n_errors != errors_before && d < static_bad_n) static_bad[d] = 1;
	cur_mod = save_mod; reach = save_reach; fsig = save_sig; fret = save_ret; locals.n = save_locals; use_floor = save_floor;
	decls.v[d].type = dt;
	decls.v[d].flags = (decls.v[d].flags & ~DF_BUSY) | DF_CHECKED;
	if (nodes.n > first) push_span(d, first, nodes.n);
	vpush(static_order, d);
	return dt;
}

/* ---- the std declaration a builtin call stands for ---- */

/* does the first parameter of builtin declaration d name the nominal type of t (Array, Map, Str, String, Thread, Channel)? */
static int first_param_is(u32 d, TypeId t) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return 0;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) != N_TY_NAME) return 0;
	const char *want = str_of(extra.v[NB(pn) + 1]);
	switch (TK(t)) {
	case TY_ARRAY: return !strcmp(want, "Array") || !strcmp(want, "Slice");   /* the reading functions take []T */
	case TY_SLICE: return !strcmp(want, "Slice");
	case TY_MAP: return !strcmp(want, "Map");
	case TY_STR: return !strcmp(want, "Str");
	case TY_STRING: return !strcmp(want, "String");
	case TY_THREAD: return !strcmp(want, "Thread");
	case TY_CHANNEL: return !strcmp(want, "Channel");
	}
	return 0;
}

/* The std declaration a call of a builtin stands for: among the #builtin fns of its builtin id, the one whose
   first parameter is the type of the call's first argument (len on a Map is std/map.pmr's, on a String
   std/string.pmr's), else the first one declared. Kept for documentation and jump to definition, so it is
   worked out on demand rather than stored per call. */
u32 builtin_decl_of_call(u32 call) {
	if (!(node_cfl[call] & C_BUILTIN) || (NK(call) != N_CALL && NK(call) != N_DOTCALL)) return NONE;
	u32 bi = node_ref[call], rec = node_aux[call];
	TypeId t0 = NONE;
	if (rec != NONE && extra.v[rec] > 0) {
		t0 = node_type[extra.v[rec + 1]];
		if (t0 != NONE && TK(t0) == TY_PTR) t0 = types.v[t0].a;
	}
	u32 best = NONE;
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_BUILTIN) || decls.v[d].aux2 != bi) continue;
		if (t0 != NONE && first_param_is(d, t0)) return d;
		if (best == NONE) best = d;
	}
	return best;
}

/* POMAR_DECL_MAP=1: lists every call of a builtin with the std declaration it stands for */
static void print_decl_map(void) {
	for (u32 n = 0; n < nodes.n; n++) {
		u32 d = builtin_decl_of_call(n);
		if (d == NONE) continue;
		u32 l1, c1, l2, c2;
		tok_pos(NT(n), &l1, &c1); tok_pos(decls.v[d].tok, &l2, &c2);
		fprintf(stderr, "%s:%u:%u: %s -> %s:%u\n", mods.v[toks.v[NT(n)].mod].path, l1, c1, str_of(decls.v[d].name),
			mods.v[toks.v[decls.v[d].tok].mod].path, l2);
	}
}

/* POMAR_RESOLVE_DECLS=1: resolves every #builtin fn signature, so a typo in a std declaration shows up as an error.
   Generic declarations are never instantiated, so nothing else would read them. */
static void lint_builtin_decls(void) {
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_BUILTIN)) continue;
		u32 n = decls.v[d].node, rec = NA(n);
		TEnv save = tenv; u32 save_mod = cur_mod;
		cur_mod = decls.v[d].mod;
		TypeId ph[16];
		if (decls.v[d].flags & DF_GENERIC) { placeholders(d, ph); tenv_set(decl_tparams(d, NULL), ph); } else tenv.n = 0;
		for (u32 i = 0; i < extra.v[rec + 1]; i++) resolve_type(NA(extra.v[extra.v[rec] + i]));
		if (extra.v[rec + 2] != NONE) resolve_type(extra.v[rec + 2]);
		tenv = save; cur_mod = save_mod;
	}
}

/* a test is a top-level fn test_<name>() in a _test file: no parameters, no result or Nothing | E. Only the
   modules named to pomar test run theirs; an imported module's _test file is in the build for its helpers alone */
static void collect_tests(u32 nd) {
	for (u32 d = 0; d < nd; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind != D_FN || !mods.v[toks.v[dd->tok].mod].tests_run) continue;
		const char *nm = str_of(dd->name);
		if (strncmp(nm, "test_", 5)) continue;
		if (dd->flags & DF_GENERIC) { error_at(dd->tok, "test function %s can't be generic", nm); continue; }
		Sig *s = &sigs.v[dd->aux];
		int res = type_void_result(s->ret);
		if (s->np || (s->ret != TYPE_NOTHING && !res)) {
			error_at(dd->tok, "test function %s takes no parameters and returns no value: fn %s() or fn %s() -> Nothing | E", nm, nm, nm); continue;
		}
		vpush(test_decls, d);
		u32 op = NONE;
		if (res) { cur_mod = dd->mod; print_init(); op = fmt_decl_for(types.v[s->ret].b, dd->tok); }
		vpush(test_err_ops, op);
	}
}

/* ---- the functions the program reaches ----
   Only the functions main (or the tests) can reach are generated: an import costs what it is used for.
   A function's nodes are the ones parsed for it, after the module's previous declaration, and the ones
   made while it was checked; every call and every fn value is a node whose node_ref is the fn. A node
   no function owns (a static's initializer, a default argument) counts as reached. The code generator
   calls this first; pomar check never does. POMAR_KEEP_ALL=1 generates everything. */

/* A block argument to an inline function, or (hi = 0) a #block parameter lo passed on to one. A block
   whose parameter only a dead arm runs is dead too, so log({ dump() }) reaches no dump in --release. */
typedef struct { u32 callee, param, lo, hi; } BlockArg;
typedef VEC(BlockArg) BlockArgs;

/* the block and text arguments of the inline calls. The parser makes a node after its children and siblings one
   after another, so a block's parsed nodes are the ones after the last sibling made before it. Nodes
   checking the block made are not counted: what they reach stays. */
static void find_block_args(BlockArgs *out, u32 nn, u32 nd) {
	for (u32 n = 0; n < nn; n++) {
		if (!(node_cfl[n] & C_INLINE) || node_ref[n] >= nd || decls.v[node_ref[n]].kind != D_FN) continue;
		u32 d = node_ref[n];
		Sig *s = &sigs.v[decls.v[d].aux];
		u32 rec = node_aux[n], np = s->np > 64 ? 64 : s->np;
		if (rec >= extra.n || rec + np > extra.n) continue;
		const u32 *res = &extra.v[rec];
		for (u32 j = 0; j < np; j++) {
			u32 a = res[j];
			int pk = a < n ? TK(sparams.v[s->pstart + j].type) : TY_BAD;
			if (pk != TY_BLOCK && pk != TY_TEXT) continue;
			if (NK(a) == N_IDENT && TK(node_type[a]) == pk) { BlockArg b = {d, j, a, 0}; vpush(*out, b); continue; }
			if (pk == TY_BLOCK && NK(a) != N_BLOCKEXPR) continue;
			u32 lo = NA(n) < a ? NA(n) + 1 : 0;
			for (u32 k = 0; k < np; k++) if (res[k] < a && res[k] + 1 > lo && res[k] != sparams.v[s->pstart + k].def) lo = res[k] + 1;
			if (lo) { BlockArg b = {d, j, lo, a + 1}; vpush(*out, b); }
		}
	}
}

/* the parameter decl a block argument binds, or NONE when it is not known */
static u32 block_param_decl(const BlockArg *b, u32 nd) {
	if (b->callee >= nd || decls.v[b->callee].kind != D_FN || (decls.v[b->callee].flags & (DF_BUILTIN | DF_GENERIC)) ||
			!(decls.v[b->callee].flags & DF_INLINE))
		return NONE;
	u32 pd = sparams.v[sigs.v[decls.v[b->callee].aux].pstart + b->param].decl;
	return pd < nd && decls.v[pd].kind == D_PARAM ? pd : NONE;
}

static COLD void kill_dead_blocks(u8 *dead, u32 nn, u32 nd) {
	/* a block argument is dead when its parameter is named only in dead nodes; that kills more, so repeat.
	   A parameter passed on to another inline function counts as named when that function's parameter does. */
	BlockArgs block_args = {0};
	find_block_args(&block_args, nn, nd);
	for (int more = block_args.n > 0; more; ) {
		more = 0;
		u8 *named = xcalloc(nd + 1);
		for (u32 i = 0; i < block_args.n; i++) if (!block_args.v[i].hi) dead[block_args.v[i].lo] |= 2;
		for (u32 k = 0; k < nn; k++) if (!dead[k] && node_ref[k] < nd && decls.v[node_ref[k]].kind == D_PARAM) named[node_ref[k]] = 1;
		for (int grew = 1; grew; ) {
			grew = 0;
			for (u32 i = 0; i < block_args.n; i++) {
				BlockArg *b = &block_args.v[i];
				if (b->hi || (dead[b->lo] & 1)) continue;
				u32 pd = block_param_decl(b, nd), bd = node_ref[b->lo];
				if (bd < nd && !named[bd] && (pd == NONE || named[pd])) { named[bd] = 1; grew = 1; }
			}
		}
		for (u32 i = 0; i < block_args.n; i++) if (!block_args.v[i].hi) dead[block_args.v[i].lo] &= 1;
		for (u32 i = 0; i < block_args.n; i++) {
			BlockArg *b = &block_args.v[i];
			if (!b->hi || dead[b->hi - 1]) continue;
			u32 pd = block_param_decl(b, nd);
			if (pd == NONE || named[pd]) continue;
			memset(dead + b->lo, 1, b->hi - b->lo);
			more = 1;
		}
		free(named);
	}
	free(block_args.v);
}

/* the nodes no function is reached from: the dead arms, and the blocks and text only they run */
static COLD u8 *dead_mask(u32 nn, u32 nd) {
	u8 *dead = xcalloc(nn + 1);
	for (u32 i = 0; i + 1 < dead_nodes.n; i += 2)
		if (dead_nodes.v[i] < dead_nodes.v[i + 1] && dead_nodes.v[i + 1] <= nn) memset(dead + dead_nodes.v[i], 1, dead_nodes.v[i + 1] - dead_nodes.v[i]);
	kill_dead_blocks(dead, nn, nd);
	return dead;
}

/* a print reaches a core::fmt, or a default printer and through it the ops of its parts */
static void reach_op(u32 d, u8 *live, VecU32 *work) {
	if (d != NONE && (d & PR_DEF) && !(d & (PR_BI | PR_NAME))) {
		u32 k = d & ~PR_DEF;
		if (deffmt_live[k]) return;
		deffmt_live[k] = 1;
		u32 first = deffmt_first.v[k], n = deffmt_nparts(deffmt_types.v[k]);
		for (u32 i = 0; i < n; i++) reach_op(deffmt_ops.v[first + i], live, work);
		return;
	}
	if (d < decls.n && !live[d] && decls.v[d].kind == D_FN) { live[d] = 1; vpush(*work, d); }
}

/* a print call reaches the core::fmt of each of its values */
static void reach_print(u32 k, u32 bi, u8 *live, VecU32 *work) {
	if (bi == BI_ASSERT || bi == BI_DUMP) {   /* the core::fmt of each part its failure shows, see assert_record */
		u32 rec = node_aux[k], a = rec + 1 + extra.v[rec], nc;
		if (bi == BI_DUMP) { reach_op(extra.v[a], live, work); a += 2; }   /* the value itself, and its deref flag */
		nc = extra.v[a + 1];
		for (u32 i = 0; i < nc; i++) reach_op(extra.v[a + 2 + 4 * i + 1], live, work);
		return;
	}
	if (bi != BI_PRINT && bi != BI_PRINTLN && bi != BI_EPRINTLN && bi != BI_FMT && bi != BI_PANIC && bi != BI_WRITE) return;
	u32 rec = node_aux[k], cn = extra.v[rec];
	for (u32 i = 0; i < cn; i++) reach_op(extra.v[rec + 1 + cn + i], live, work);
}

/* a node #dump flagged reaches the core::fmt of its value and of each part */
static COLD void reach_dumped(u32 k, u8 *live, VecU32 *work) {
	for (u32 i = 0; i < dump_recs.n; i += 2) {
		if (dump_recs.v[i] != k) continue;
		u32 a = dump_recs.v[i + 1], nc = extra.v[a + 3];
		reach_op(extra.v[a], live, work);
		for (u32 j = 0; j < nc; j++) reach_op(extra.v[a + 4 + 4 * j + 1], live, work);
		return;
	}
}

typedef struct { u32 lo, hi, next; } Iv;   /* a function's node interval, in a list per function */

void prune_fns(void) {
	free(deffmt_live); deffmt_live = xcalloc(deffmt_types.n + 1);
	u32 nn = nodes.n, nd = decls.n;
	/* each function's node intervals, as a list per decl: iv_head[d] is 1 + its first, 0 for none */
	VEC(Iv) ivs = {0};
	u32 *iv_head = xcalloc(sizeof(u32) * (nd + 1));
	u8 *owned = xcalloc(nn + 1);
	free(fn_nodes); fn_nodes = xcalloc(sizeof(u32) * (nd + 1));
	#define ADD_IV(d_, lo_, hi_) do { Iv iv_ = {(lo_), (hi_), iv_head[d_]}; vpush(ivs, iv_); iv_head[d_] = ivs.n; \
		fn_nodes[d_] += iv_.hi - iv_.lo; memset(owned + iv_.lo, 1, iv_.hi - iv_.lo); } while (0)
	/* parsed functions: modules are parsed one after another, a fn node comes after its body, and the
	   fn decls were made in the order of the items, so the two walk together */
	u32 fd = 0, lo = 0;
	for (u32 m = 0; m < mods.n; m++) {
		u32 root = mods.v[m].root;
		if (root == NONE || root >= nn) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 it = extra.v[NA(root) + i];
			if (it >= nn || it < lo) continue;
			while (fd < nd && (decls.v[fd].kind != D_FN || (decls.v[fd].flags & DF_INSTANCE) || decls.v[fd].node < it)) fd++;
			if (fd < nd && decls.v[fd].node == it) ADD_IV(fd, lo, it + 1);
			/* a global's initializer the same way: reached below, in init order */
			if (NK(it) == N_STATIC && node_ref[it] < nd && decls.v[node_ref[it]].kind == D_STATIC) ADD_IV(node_ref[it], lo, it + 1);
			lo = it + 1;
		}
		lo = root + 1;
	}
	/* instances, and the nodes checking each function or initializer made */
	for (u32 i = 0; i < fn_spans.n; i++)
		if (fn_spans.v[i].hi > fn_spans.v[i].lo && fn_spans.v[i].hi <= nn) ADD_IV(fn_spans.v[i].d, fn_spans.v[i].lo, fn_spans.v[i].hi);
	#undef ADD_IV
	u8 *live = xcalloc(nd + 1);
	VecU32 work = {0};
	/* the arms a build constant rules out reach nothing */
	u8 *dead = dead_nodes.n ? dead_mask(nn, nd) : NULL;
	/* gl: the globals that stay. A live function or a node outside any function marks the globals it names
	   in the same walk that finds its callees; an initializer's names wait until it is known to stay (below). */
	u8 *gl = xcalloc(nd + 1);
	VecU32 gw = {0};
	#define REACH(k_, mark_) do { u32 r_ = node_ref[k_]; u32 cfl_ = node_cfl[k_]; \
		if (UNLIKELY(NF(k_) & F_DUMP) && !(dead && dead[k_])) reach_dumped(k_, live, &work); \
		if (cfl_ & C_BUILTIN) { if ((NK(k_) == N_CALL || NK(k_) == N_DOTCALL) && !(dead && dead[k_])) reach_print(k_, r_, live, &work); } \
		else if (r_ < nd) { \
			u8 kd_ = decls.v[r_].kind; \
			if (kd_ == D_FN) { if (!live[r_] && !(dead && dead[k_])) { live[r_] = 1; vpush(work, r_); } } \
			else if ((mark_) && kd_ == D_STATIC && !gl[r_]) { gl[r_] = 1; vpush(gw, r_); } } } while (0)
	/* the initializers: a function one names (its address, or a call laid out as data) stays, and so does
	   the global: std globals nothing live reads (unicode's tables in a program that never asks) are not
	   emitted, but one whose initializer calls a function stays, its callee made live here */
	for (u32 i = 0; i < static_order.n; i++) {
		u32 d = static_order.v[i], keep = !mods.v[decls.v[d].mod].is_std || (NF(decls.v[d].node) & F_DISCARD);
		for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
			for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) {
				u32 r = node_ref[k];
				if (!keep && r < nd && !(node_cfl[k] & C_BUILTIN) && decls.v[r].kind == D_FN) keep = 1;
				REACH(k, 0);
			}
		if (keep && !gl[d]) { gl[d] = 1; vpush(gw, d); }
	}
	/* then the rest: nodes outside any function or initializer, main and the tests */
	for (u32 k = 0; k < nn; k++) if (!owned[k]) REACH(k, 1);
	if (main_decl != NONE && !live[main_decl]) { live[main_decl] = 1; vpush(work, main_decl); }
	if (main_err_op != NONE) reach_op(main_err_op, live, &work);   /* the entry prints main's error */
	for (u32 i = 0; i < test_decls.n; i++) if (!live[test_decls.v[i]]) { live[test_decls.v[i]] = 1; vpush(work, test_decls.v[i]); }
	for (u32 i = 0; i < test_err_ops.n; i++) if (test_err_ops.v[i] != NONE) reach_op(test_err_ops.v[i], live, &work);   /* the entry prints a test's error */
	for (u32 i = 0; i < export_decls.n; i++) if (!live[export_decls.v[i]]) { live[export_decls.v[i]] = 1; vpush(work, export_decls.v[i]); }
	/* an op::cmp a sort orders by and an op::eq that compares inside optionals are called by gen's code, which no node refers to */
	for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) { u32 d = sort_cmps.v[i + 1]; if (!live[d]) { live[d] = 1; vpush(work, d); } }
	for (u32 i = 0; i + 1 < opt_eqs.n; i += 2) { u32 d = opt_eqs.v[i + 1]; if (!live[d]) { live[d] = 1; vpush(work, d); } }
	for (u32 i = 1; i < key_ops.n; i++) { u32 d = key_ops.v[i]; if (i % 3 && !live[d]) { live[d] = 1; vpush(work, d); } }
	while (work.n) {
		u32 d = work.v[--work.n];
		int mark = decls.v[d].kind == D_FN;   /* a function marks the globals it names */
		for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
			for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) REACH(k, mark);
	}
	#undef REACH
	for (u32 d = 0; d < nd && d < fn_used_n; d++)
		if (live[d] && !fn_checked[d] && !fn_used[d] && decls.v[d].kind == D_FN && mods.v[decls.v[d].mod].is_std &&
				!(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN | DF_INSTANCE)))
			error_at(decls.v[d].tok, "compiler bug: %s is reached but its body was never checked (lazy std)", str_of(decls.v[d].name));
	u32 o = 0;
	for (u32 i = 0; i < fn_order.n; i++) if (live[fn_order.v[i]]) fn_order.v[o++] = fn_order.v[i];
	fn_order.n = o;
	/* the globals a kept global's initializer names stay too */
	free(static_dead); static_dead = xcalloc(nd + 1);
	while (gw.n) {
		u32 d = gw.v[--gw.n];
		for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
			for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) {
				u32 r = node_ref[k];
				if (!(node_cfl[k] & C_BUILTIN) && r < nd && decls.v[r].kind == D_STATIC && !gl[r]) { gl[r] = 1; vpush(gw, r); }
			}
	}
	u32 so = 0;
	for (u32 i = 0; i < static_order.n; i++) { u32 d = static_order.v[i]; if (gl[d]) static_order.v[so++] = d; else static_dead[d] = 1; }
	static_order.n = so;
	free(gl); free(gw.v);
	free(ivs.v); free(iv_head); free(owned); free(live); free(work.v); free(dead);
}

/* ---- an inline function whose body is pasted many times ---- */

/* an inline function in the paste lists: the sites that call it and the sites in its body, 1 + index, 0 ends */
typedef struct { u32 decl, calls, sites; u8 runs_known, copies_known; double runs, copies; } PasteFn;
static PasteFn *paste_fns;
static u32 *paste_fn_of, *paste_next_call, *paste_next_site;   /* per decl: 1 + its PasteFn; per site: the next of its list */
static double *paste_rel_of;

static double paste_runs(u32 f);
/* how many times site s is pasted for one copy of its owner's body: a block argument, once per run of that block */
static double paste_rel(u32 s) {
	if (paste_rel_of[s] < 0) {
		u32 up = pastes.v[s].up;
		paste_rel_of[s] = up == NONE ? 1 : paste_rel(up) * paste_runs(paste_fn_of[pastes.v[up].callee] - 1);
	}
	return paste_rel_of[s];
}
/* how many times one call of f pastes the block it is given */
static double paste_runs(u32 f) {
	if (paste_fns[f].runs_known) return paste_fns[f].runs;
	paste_fns[f].runs_known = 1;
	double runs = 0;
	for (u32 s = paste_fns[f].sites; s; s = paste_next_site[s - 1]) {
		Paste *x = &pastes.v[s - 1];
		if (x->callee == NONE) runs += paste_rel(s - 1);
		else if (x->handed) runs += paste_rel(s - 1) * paste_runs(paste_fn_of[x->callee] - 1);
	}
	return paste_fns[f].runs = runs;
}
/* how many copies of f's body the program holds: a call inside another inline function counts once per copy of that one */
static double paste_copies(u32 f) {
	if (paste_fns[f].copies_known) return paste_fns[f].copies;
	paste_fns[f].copies_known = 1;
	double copies = 0;
	for (u32 s = paste_fns[f].calls; s; s = paste_next_call[s - 1]) {
		u32 o = pastes.v[s - 1].owner;
		copies += paste_rel(s - 1) * (o != NONE && paste_fn_of[o] ? paste_copies(paste_fn_of[o] - 1) : 1);
	}
	return paste_fns[f].copies = copies;
}
/* the nodes of a function's body: they follow its last parameter and return type, or start where a lazy body was parsed */
static u32 body_nodes(u32 d) {
	u32 rec = NA(decls.v[d].node), body = extra.v[rec + 3], np = extra.v[rec + 1];
	if (body == NONE) return 0;
	u32 before = extra.v[rec + 4] != NONE ? extra.v[rec + 4] - 1 : extra.v[rec + 2] != NONE ? extra.v[rec + 2] : np ? extra.v[extra.v[rec] + np - 1] : body - 1;
	return body - before;
}

/* all three must hold: a helper of a few lines may be pasted any number of times, a long body a few times */
enum { PASTE_MIN_COPIES = 8, PASTE_MIN_NODES = 250, PASTE_MIN_TOTAL = 8000 };

static COLD void warn_pastes(void) {
	u32 ns = pastes.n, nf = 0;
	paste_fn_of = xcalloc(sizeof(u32) * (decls.n + 1));
	paste_fns = xcalloc(sizeof(PasteFn) * (2 * ns + 1));
	paste_next_call = xcalloc(sizeof(u32) * 2 * ns); paste_next_site = paste_next_call + ns;
	paste_rel_of = xrealloc(NULL, sizeof(double) * ns);
	#define PASTE_FN(d_) (paste_fn_of[d_] ? paste_fn_of[d_] - 1 : (paste_fns[nf].decl = (d_), paste_fn_of[d_] = ++nf, nf - 1))
	for (u32 s = 0; s < ns; s++) {
		u32 o = pastes.v[s].owner, c = pastes.v[s].callee;
		paste_rel_of[s] = -1;
		if (o != NONE && sigs.v[decls.v[o].aux].is_inline) { u32 f = PASTE_FN(o); paste_next_site[s] = paste_fns[f].sites; paste_fns[f].sites = s + 1; }
		if (c != NONE) { u32 f = PASTE_FN(c); paste_next_call[s] = paste_fns[f].calls; paste_fns[f].calls = s + 1; }
	}
	#undef PASTE_FN
	for (u32 f = 0; f < nf; f++) paste_copies(f);
	/* the instances of a generic are one declaration: the first one takes the copies of the rest */
	for (u32 k = 0; k < fn_insts.n; k++) {
		u32 f = paste_fn_of[fn_insts.v[k].result], g = fn_insts.v[k].decl;
		if (!f) continue;
		if (!paste_fn_of[g]) paste_fn_of[g] = f;
		else if (paste_fn_of[g] != f) { paste_fns[paste_fn_of[g] - 1].copies += paste_fns[f - 1].copies; paste_fns[f - 1].copies = 0; }
	}
	for (u32 f = 0; f < nf; f++) {
		u32 d = paste_fns[f].decl, nodes_each = body_nodes(d);
		double copies = paste_fns[f].copies;
		if (copies < PASTE_MIN_COPIES || nodes_each < PASTE_MIN_NODES || copies * nodes_each < PASTE_MIN_TOTAL) continue;
		Sig *sg = &sigs.v[decls.v[d].aux];
		SigParam *last = &sparams.v[sg->pstart + sg->np - 1];   /* the #block; a #text function may end in another parameter */
		int block = TK(last->type) == TY_BLOCK;
		warn_at(decls.v[d].tok, "%s is expanded %.0f times, about %u nodes each: move what does not %s %s into an ordinary function",
			str_of(decls.v[d].name), copies, nodes_each, block ? "call" : "need", block ? str_of(last->name) : "its text");
	}
	free(paste_fn_of); free(paste_fns); free(paste_next_call); free(paste_rel_of);
}

/* ---- inline cycles ---- */
static int cmp_u32(const void *a, const void *b) { u32 x = *(const u32 *)a, y = *(const u32 *)b; return x < y ? -1 : x > y; }
static u32 sorted_find(const u32 *v, u32 n, u32 x) {
	u32 lo = 0, hi = n;
	while (lo + 1 < hi) { u32 mid = lo + (hi - lo) / 2; if (v[mid] <= x) lo = mid; else hi = mid; }
	return lo;
}

/* An inline function may not reach itself. The functions on a cycle are found in one walk over the call graph
   (Tarjan's components); only for those is the call that closes the cycle searched, inside the component. */
static COLD void check_inline_cycles(void) {
	u32 m = inline_edges.n / 3;
	if (!m) return;
	/* the functions with an edge, numbered in declaration order: the errors come out in that order */
	TmpMark mark = tmp_mark();
	u32 *ids = tmp_take(2 * m), n = 0;
	for (u32 e = 0; e < m; e++) { ids[2 * e] = inline_edges.v[3 * e]; ids[2 * e + 1] = inline_edges.v[3 * e + 1]; }
	qsort(ids, 2 * (size_t)m, sizeof(u32), cmp_u32);
	for (u32 i = 0; i < 2 * m; i++) if (!n || ids[n - 1] != ids[i]) ids[n++] = ids[i];
	/* per function its calls, in the order they were met */
	u32 *from = tmp_take(3 * m), *to = from + m, *adj = to + m, *first = tmp_take(n + 2);
	for (u32 e = 0; e < m; e++) {
		from[e] = sorted_find(ids, n, inline_edges.v[3 * e]); to[e] = sorted_find(ids, n, inline_edges.v[3 * e + 1]);
		first[from[e] + 2]++;
	}
	for (u32 x = 0; x < n; x++) first[x + 2] += first[x + 1];
	for (u32 e = 0; e < m; e++) adj[first[from[e] + 1]++] = e;
	/* num: 1 + the order of the first visit, 0 before it; comp: the component, NONE while the function is on stk */
	u32 *num = tmp_take(6 * n), *low = num + n, *comp = low + n, *cur = comp + n, *stk = cur + n, *walk = stk + n;
	u8 *on_cycle = (u8 *)tmp_take(n / 4 + 1);
	u32 counter = 0, ncomp = 0, nstk = 0, any = 0;
	memset(comp, 0xff, (size_t)n * sizeof(u32));
	for (u32 x = 0; x < n; x++) cur[x] = first[x];
	for (u32 root = 0; root < n; root++) {
		if (num[root]) continue;
		u32 nwalk = 0;
		num[root] = low[root] = ++counter; stk[nstk++] = root; walk[nwalk++] = root;
		while (nwalk) {
			u32 x = walk[nwalk - 1];
			if (cur[x] < first[x + 1]) {
				u32 y = to[adj[cur[x]++]];
				if (y == x) on_cycle[x] = 1, any = 1;
				if (!num[y]) { num[y] = low[y] = ++counter; stk[nstk++] = y; walk[nwalk++] = y; }
				else if (comp[y] == NONE && num[y] < low[x]) low[x] = num[y];
				continue;
			}
			nwalk--;
			if (nwalk && low[x] < low[walk[nwalk - 1]]) low[walk[nwalk - 1]] = low[x];
			if (low[x] != num[x]) continue;
			u32 base = nstk;
			while (stk[--base] != x) { }
			for (u32 i = base; i < nstk; i++) { comp[stk[i]] = ncomp; if (nstk - base > 1) on_cycle[stk[i]] = 1, any = 1; }
			nstk = base; ncomp++;
		}
	}
	/* the call reported is the first one back to d that a walk from d meets, taking the newest function first */
	if (any) memset(low, 0xff, (size_t)n * sizeof(u32));   /* now: the d whose walk has seen the function */
	for (u32 d = 0; d < n && any; d++) {
		if (!on_cycle[d] || decls.v[ids[d]].kind != D_FN || !(decls.v[ids[d]].flags & DF_INLINE)) continue;
		u32 at_tok = NONE;
		nstk = 0; stk[nstk++] = d;
		while (nstk && at_tok == NONE) {
			u32 x = stk[--nstk];
			for (u32 i = first[x]; i < first[x + 1]; i++) {
				u32 y = to[adj[i]];
				if (y == d) { at_tok = inline_edges.v[3 * adj[i] + 2]; break; }
				if (comp[y] == comp[d] && low[y] != d) { low[y] = d; stk[nstk++] = y; }
			}
		}
		error_at(at_tok, "inline function %s calls itself", str_of(decls.v[ids[d]].name));
	}
	tmp_release(mark);
}

/* ---- check_program: the passes, in order ---- */

static void check_mains(u32 nd) {
	for (u32 d = 0; d < nd; d++) {
		Decl *dd = &decls.v[d];
		if (!is_entry_main(dd)) continue;
		if (dd->mod == 0) main_decl = d;
		if (NF(dd->node) & F_EXPORTFN) { error_at(dd->tok, "fn main cannot be marked #export"); continue; }
		if (dd->flags & DF_GENERIC) { error_at(dd->tok, "main cannot be generic"); continue; }
		Sig *s = &sigs.v[dd->aux];
		if (s->np || (s->ret != TYPE_NOTHING && !type_void_result(s->ret)))
			error_at(dd->tok, "main takes no parameters and returns no value: fn main() or fn main() -> Nothing | E");
		else if (d == main_decl && !test_build && type_void_result(s->ret)) {
			cur_mod = dd->mod;
			print_init();
			main_err_op = fmt_decl_for(types.v[s->ret].b, dd->tok);
		}
	}
	if (test_build || main_decl != NONE) return;
	if (export_decls.n && (lib_build || check_only)) return;
	if (lib_build) error_at(NONE, "a library has no #export fn and no fn main()");
	else if (check_need_main) error_at(NONE, "the main module has no fn main()");
}

void check_program(void) {
	sema_tables_grow();
	S_Maybe = intern_c("Maybe"); S_Str = intern_c("Str"); S_String = intern_c("String"); S_Array = intern_c("Array");
	S_Slice = intern_c("Slice"); S_Map = intern_c("Map");
	S_Result = intern_c("Result"); S_Nothing = intern_c("Nothing"); S_Never = intern_c("Never"); S_NoCopy = intern_c("NoCopy");
	S_value = intern_c("value"); S_main = intern_c("main"); S_blank = intern_c("_"); S_ptr = intern_c("ptr");
	S_len = intern_c("len"); S_cap = intern_c("cap"); S_file = intern_c("file"); S_line = intern_c("line");
	for (u32 i = 0; i < PRE_COUNT; i++) prelude_modules[i].qualifier = intern_c(prelude_modules[i].name);

	for (int b = 1; b < BI_COUNT; b++) bi_ids[b] = intern_c(bi_names[b]);
	bi_mem_ns = intern_c("mem"); bi_op_ns = intern_c("op");
	mod_has_use = xcalloc(mods.n + 1);
	ZONE("collect declarations", NULL);
	for (u32 m = 0; m < mods.n; m++) collect_module(m);
	for (u32 i = 0; i < pending_uses.n; i++) { u32 n = pending_uses.v[i]; cur_mod = mods.v[toks.v[NT(n)].mod].unit; declare_use(n, cur_mod, 1); }
	ZONE_END();
	u32 nd = decls.n;
	ZONE("resolve types", NULL);
	filling_types++;
	error_hook = inst_error_note;   /* an error inside an instance gets a note naming it; inst_ctx is NONE elsewhere */
	/* error sets first: they name only errors, and a *fn field asks whether its set is own */
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC) && NK(decls.v[d].node) == N_ERRSET) resolve_type_decl(d);
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC) && NK(decls.v[d].node) != N_ERRSET) resolve_type_decl(d);
	filling_types--;
	/* laid out before the waiting checks run, so a type that holds itself is reported at its declaration */
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC)) {
		cur_mod = decls.v[d].mod; type_layout(decls.v[d].type, decls.v[d].tok);
	}
	fill_checks_drain();
	source_location_type();
	ZONE_END();
	ZONE("resolve signatures", NULL);
	resolve_sigs();
	resolve_hooks(nd);
	check_type_fns(nd);
	ZONE_END();
	/* lazy std, before anything checks a body: the defaults and the initializers refer to functions too */
	int lazy = !test_build && (check_need_main || lib_build) && !getenv("POMAR_CHECK_ALL");
	fn_used = xcalloc(nd + 1); fn_checked = xcalloc(nd + 1); fn_used_n = nd;
	free(static_bad); static_bad = xcalloc(nd + 1); static_bad_n = nd;
	for (u32 i = 0; i < export_decls.n; i++) mark_fn_used(export_decls.v[i]);
	check_mains(nd);
	if (test_build) collect_tests(nd);
	if (getenv("POMAR_RESOLVE_DECLS")) lint_builtin_decls();
	/* an instance made by a default is skipped here: its own defaults need its type arguments, see below */
	ZONE("check defaults and statics", NULL);
	for (u32 s = 0; s < sigs.n; s++) if (!(decls.v[sigs.v[s].decl].flags & DF_INSTANCE)) check_defaults(s);
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_STATIC) { reset_fn_state(); static_type(d); }
	ZONE_END();
	#define LAZY_STD(d_) (lazy && mods.v[decls.v[d_].mod].is_std)
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN)) && !is_hook_decl(d) && !LAZY_STD(d)) {
		fn_checked[d] = 1;
		u32 first = nodes.n;
		ZONE("check fn", str_of(decls.v[d].name));
		check_fn(d);
		ZONE_END();
		push_span(d, first, nodes.n);
		if (!(decls.v[d].flags & DF_INLINE)) vpush(fn_order, d);
	}
	/* the std functions something refers to, and the instances the program uses, including ones those make:
	   each round can refer to more, so until nothing new */
	u32 inst_i = 0;
	for (int progress = 1; progress; ) {
	progress = 0;
	if (lazy) for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN)) && !is_hook_decl(d) &&
			LAZY_STD(d) && fn_used[d] && !fn_checked[d]) {
		fn_checked[d] = 1; progress = 1;
		u32 first = nodes.n;
		ZONE("check std fn", str_of(decls.v[d].name));
		check_fn(d);
		ZONE_END();
		push_span(d, first, nodes.n);
		if (!(decls.v[d].flags & DF_INLINE)) vpush(fn_order, d);
	}
	for (u32 i = inst_i; i < pending_insts.n; i++, inst_i++) {
		progress = 1;
		u32 d2 = pending_insts.v[i];
		ZONE("check instance", str_of(decls.v[d2].name));
		Inst *fi = fn_inst_of(d2);
		if (fi) {
			u32 idx = (u32)(fi - fn_insts.v);
			tenv_set(decl_tparams(fi->decl, NULL), fi->args);
			inst_ctx = idx; inst_ctx_type = 0;
			err_site = fi->site;
			inst_mod = fi->user_mod;
		} else {   /* a generated JSON conversion already has concrete types */
			tenv.n = 0; inst_ctx = NONE;
			err_site = decls.v[d2].tok;
		}
		u32 first = nodes.n;
		check_defaults(decls.v[d2].aux);
		check_fn(d2);
		push_span(d2, first, nodes.n);
		inst_ctx = NONE;
		err_site = NONE;
		inst_mod = NONE;
		tenv.n = 0;
		if (!(decls.v[d2].flags & DF_INLINE)) vpush(fn_order, d2);
		ZONE_END();
	}
	}
	#undef LAZY_STD

	error_hook = NULL;
	ZONE("check constant globals", NULL);
	check_static_consts();
	ZONE_END();
	ZONE("check the whole program", NULL);   /* case cover, inline cycles */
	if (case_checks.n) check_case_cover();
	check_inline_cycles();
	ZONE_END();
	if (!errors_quiet) { lint_imports(); lint_unused_decls(); lint_unused_params(); }
	if (lint_fix_mode) lint_fixes_settle();
	if (pastes.n && !n_errors && !diag_collect && !errors_quiet) warn_pastes();
	if (getenv("POMAR_DECL_MAP")) print_decl_map();
}

/* if x == { } with no else: the cases must list every value, true and false, or every variant of an enum without
   payloads; else the else is needed. With an else they must not, or the else never runs. Entries whose read of x
   or panic call was never checked (an unused std function) are skipped */
static COLD void check_case_cover(void) {
	for (u32 e = 0; e + 3 < case_checks.n; e += 4) {
		u32 call = case_checks.v[e], ref = case_checks.v[e + 1], rec = case_checks.v[e + 2], ncase = case_checks.v[e + 3];
		int has_else = (ncase & CASE_HAS_ELSE) != 0;
		ncase &= ~CASE_HAS_ELSE;
		u32 checked = has_else ? ref : call;
		if (checked >= nodes.n || !(node_cfl[checked] & C_CHECKED)) continue;
		TypeId t = node_type[ref];
		if (t == NONE || t >= types.n) continue;
		if (TK(t) == TY_PTR) t = types.v[t].a;
		if (TK(t) == TY_BAD) continue;
		u32 nv = t == TYPE_BOOL ? 2 : TK(t) == TY_ENUM && (types.v[t].flags & TF_ENUMLIKE) ? types.v[t].count : 0;
		u32 iftok = NT(call);
		if (!nv && has_else) continue;
		if (!nv) { error_at(iftok, "if x == { } needs an else case, last: else => ...; only true and false, or every variant of an enum, need none"); continue; }
		TmpMark mark = tmp_mark();
		u8 *got = (u8 *)tmp_take(nv / 4 + 1);   /* an enum has no variant limit */
		for (u32 i = 0, at = rec; i < ncase; i++) {
			u32 np = extra.v[at++];
			for (u32 k = 0; k < np; k++) {
				u32 p = extra.v[at++];
				if (t == TYPE_BOOL) { if (NK(p) == N_BOOL) got[NX(p) ? 1 : 0] = 1; continue; }
				u32 lo = NONE, hi = NONE;
				span_of(p, &lo, &hi);
				if (lo == NONE) continue;
				/* mod::Color.Red: the last name */
				if (lo + 2 < toks.n && toks.v[lo + 1].kind == T_COLONCOLON) lo += 2;
				while (lo + 2 < toks.n && toks.v[lo + 1].kind == T_DOT && (toks.v[lo + 2].kind == T_TIDENT || toks.v[lo + 2].kind == T_IDENT)) lo += 2;
				for (u32 v = 0; v < nv; v++) if (tfields.v[types.v[t].fields + v].name == TOKSTR(lo)) got[v] = 1;
			}
			at++;   /* the body */
		}
		if (has_else) {
			for (u32 v = 0; v < nv; v++) if (!got[v]) goto next;
			u32 et = NT(call);   /* call is the else body, after else => */
			for (u32 back = 0; back < 4 && et > 0 && toks.v[et].kind != T_ELSE; back++) et--;
			if (t == TYPE_BOOL) error_at(et, "true and false are both handled: the else never runs");
			else error_at(et, "every variant of %s is handled: the else never runs", type_str(t));
			goto next;
		}
		char miss[440]; size_t l = 0; u32 nm = 0, named = 0;
		for (u32 v = 0; v < nv; v++) if (!got[v]) {
			const char *vn = t == TYPE_BOOL ? (v ? "true" : "false") : str_of(tfields.v[types.v[t].fields + v].name);
			if (named == nm && l < 300) { buf_addf(miss, sizeof miss, &l, "%s%.90s", nm ? ", " : "", vn); named++; }
			nm++;
		}
		if (nm > named) snprintf(miss + l, sizeof miss - l, " and %u more", nm - named);
		if (nm) error_at(iftok, "if x == { } covers not every value, %s missing: list %s, or write else => ...", miss, nm > 1 ? "them" : "it");
	next:
		tmp_release(mark);
	}
}

/* a build that goes on to code generation: what only checking read goes back first */
void check_free_scratch(void) {
	free(mtab_k); free(mtab_v); mtab_k = NULL; mtab_v = NULL; mtab_cap = mtab_n = 0;
	for (u32 i = 0; i < tmp_chunks.n; i++) free(tmp_chunks.v[i]);
	tmp_chunks.n = tmp_caps.n = 0; tmp_chunk = tmp_used = 0;
	free(ml_slot.v); memset(&ml_slot, 0, sizeof ml_slot);
}

void check_reset(void) {
	tables_n = 0;   /* sema_tables_grow fills the side tables again, in the memory they have */
	u32map_clear(&conv_map);
	tmp_chunk = tmp_used = 0;
	main_decl = NONE; main_err_op = NONE; test_decls.n = 0; test_err_ops.n = 0; export_decls.n = 0;
	for (u32 i = 0; i < PRE_COUNT; i++) prelude_modules[i].mod = NONE;
	pr_writer_type = NONE; allocator_decl = NONE;
	json_mod = NONE; json_defaults.n = 0;
	deffmt_types.n = deffmt_first.n = deffmt_ops.n = 0; free(deffmt_live); deffmt_live = NULL; free(fn_nodes); fn_nodes = NULL;
	fn_order.n = 0; spawn_types.n = 0; static_order.n = 0;
	if (mtab_cap) memset(mtab_v, 0xff, mtab_cap * sizeof *mtab_v);
	mtab_n = 0; hook_sigs.n = hook_params.n = hook_groups = 0;
	cur_mod = 0; next_error_tag = 1;
	for (u32 i = 0; i < mod_imports.n; i++) mod_imports.v[i].n = 0;
	mod_uses.n = 0; free(mod_has_use); mod_has_use = NULL; block_uses = 0; use_floor = 0;
	tenv.n = 0; generic_hint = NONE;
	type_insts.n = 0; fn_insts.n = 0; pending_insts.n = 0; inst_index_clear(&type_ix); inst_index_clear(&fn_ix); inst_index_clear(&fn_by_result); inst_ctx = NONE; sort_cmps.n = 0; opt_eqs.n = 0; key_ops.n = 0; typeid_n = 0; typeid_cap = 0;
	filling_types = 0; own_checks.n = 0; fn_param_checks.n = 0; block_own_fixes.n = 0; prefix_checks.n = 0; build_flags_asked.n = 0;
	dead_nodes.n = 0; have_build = 0; fnptr_types.n = 0; pending_uses.n = 0; case_pairs.n = 0;
	locals.n = 0; scope_marks.n = 0; paths.n = 0; consumed_bits.n = 0; loops.n = 0; narrows.n = 0;
	fsig = NULL; fsig_id = 0; fret = 0; reach = 0;
	if (mod_pub) { for (u32 i = 0; i < mod_pub_n; i++) free(mod_pub[i].v); free(mod_pub); mod_pub = NULL; }
	suppress_use = 0; in_unsafe = 0; for_block_body = NONE; for_node_cur = NONE; write_ctx = 0;
	ctor_seeded = 0;
	inline_edges.n = 0; pastes.n = 0; paste_up = NONE; fn_spans.n = 0; idx_lint_said.n = 0; mut_lint_said.n = 0; local_lint_said.n = 0; ml_slot.n = 0;
	if (lint_said_bytes) memset(lint_said, 0, lint_said_bytes);
	lint_fixes_clear();
	bsigs.n = 0; bsig_types.n = 0; if (bsig_cap) memset(bsig_tab, 0, bsig_cap * sizeof *bsig_tab);
	memset(bpat_last, 0, sizeof bpat_last); memset(bsig_last, 0, sizeof bsig_last); memset(slice_ptrs, 0, sizeof slice_ptrs);
	/* what a walk sets around a call and puts back after it: an error bail leaves it as it was mid-walk */
	dump_recs.n = 0; dump_ctx_node = dump_stmt_node = NONE; dump_ctx_exp = 0; dump_ctx_mv = 0;
	for_paste = 0; bits_conflict = 0; rule_allocator = NONE;
	unify_compare = 0; fn_tail_if = NONE; fn_tail_expr = NONE; orelse_up = NONE; saw_tparam = 0; inst_mod = NONE; inst_ctx_type = 0; checking_default = 0;
	cur_fn = NONE; ctor_fields_of = NONE; text_node = NONE; global_ok = 0; cont_more = 0; dot_recv = NONE; allocator_missing = 0;
	lends_elements = NONE;
	plain_own_said = NONE; snaps.n = 0; narrowed_mut.n = 0; kept_ptrs.n = 0; mod_pub_n = 0;
	free(fn_used); fn_used = NULL; free(fn_checked); fn_checked = NULL; fn_used_n = 0;
	sourceloc_file_off = sourceloc_line_off = 0; prelude_op_mod = prelude_mem_mod = NONE;
	free(static_dead); static_dead = NULL;
	error_hook = NULL; err_site = err_moved_from = NONE; err_peeking = 0; errors_quiet = 0;
	fn_errors_before = 0; param_unread_fns.n = 0;
}
