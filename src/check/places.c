/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Expressions
 * ====================================================================== */

enum { MV_BORROW, MV_MOVE, MV_RET, MV_DISCARD };

static int suppress_use;
static int in_unsafe;
/* the one node that may be text (a #text name or "a ${x}"): a print or #text argument itself, not what is nested in it */
static u32 text_node = NONE;
static void check_alloc_effect(u32 n, int alloc, const char *name) {
	if (!alloc) return;
	if (!(node_cfl[n] & C_ALLOC_CALL)) error_at(NT(n), "%s gets memory from the OS: write #alloc %s(...)", name, name);
	if (fsig && !sigs.v[fsig_id].is_alloc) error_at(NT(n), "only an #alloc fn may call %s", name);
	if (!fsig && !checking_default) error_at(NT(n), "a global initializer cannot call #alloc %s: module globals must be compile-time constants", name);
}

static int global_ok;   /* checking the place of #unsafe set or #unsafe &mut: a global let mut is writable */
static u32 for_block_body = NONE;   /* body supplied by a for loop to the call being checked */
static u32 for_node_cur = NONE;

/* an if x as V in scope: x narrows when it is a local holding the enum by value (why == 0); for
   anything else, why says what it is, for the error on reaching into the payload */
typedef struct { u32 place; TypeId vt, u; u32 off; int why, all, said; } Narrow;
static VEC(Narrow) narrows;

static TypeId check_expr(u32 n, TypeId exp);
static TypeId check_value(u32 n, TypeId exp, int mv);
static void check_stmt(u32 n);
static TypeId check_block(u32 n);
static void lint_mut_scope(u32 blk);
static TypeId check_block_value(u32 n, TypeId exp);
static TypeId check_if(u32 n, TypeId exp, int as_value);
static TypeId check_match(u32 n, TypeId exp, int as_value);
static void check_ifas(u32 n);
static TypeId check_ifas_v(u32 n, TypeId exp, int as_value);
static TypeId check_iflet_v(u32 n, TypeId exp, int as_value);
static TypeId check_call(u32 n, TypeId exp);
static int own_recv(u32 call, u32 tok);
static void check_block_body(u32 *ptoks, u32 np, u32 body, TypeId bt, int kind_block, int own_block, StrId fn, const char *nobreak, u32 tok, u32 rec_out);

/* ---- places: what is one, where it lives, whether it may be written ---- */

static TypeId set_type(u32 n, TypeId t) { node_type[n] = t; return t; }
/* a variant value used where no type is expected is a value of its enum */
static TypeId decay(TypeId t) { return (types.v[t].flags & TF_VARIANT) ? types.v[t].a : t; }

/* an untyped constant: number literals joined by arithmetic. It takes its type from
   the context, like a Go constant, and is folded to one value (fold_const). A char
   literal joins one as an operand; alone it stays a u8 */
static int lit_operand(u32 n);
static int is_lit(u32 n) {
	switch (NK(n)) {
	case N_INT: case N_FLOAT: return 1;
	case N_UN: return (NX(n) == T_MINUS || NX(n) == T_TILDE) && lit_operand(NA(n));
	case N_BIN:
		switch (NX(n)) {
		case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT:
		case T_AMP: case T_PIPE: case T_CARET: case T_SHL: case T_SHR: return lit_operand(NA(n)) && lit_operand(NB(n));
		}
	}
	return 0;
}
static int lit_operand(u32 n) { return NK(n) == N_CHAR || is_lit(n); }
static int lit_has_float(u32 n) {
	switch (NK(n)) {
	case N_FLOAT: return 1;
	case N_UN: return lit_has_float(NA(n));
	case N_BIN: return lit_has_float(NA(n)) || lit_has_float(NB(n));
	}
	return 0;
}
static int lit_has_char(u32 n) {
	switch (NK(n)) {
	case N_CHAR: return 1;
	case N_UN: return lit_has_char(NA(n));
	case N_BIN: return lit_has_char(NA(n)) || lit_has_char(NB(n));
	}
	return 0;
}
/* an untyped constant's type where the context asks for none: f64 with a float literal,
   u8 with a char literal (as the char alone is), else int */
static TypeId lit_default(u32 n) { return lit_has_float(n) ? TYPE_F64 : lit_has_char(n) ? TYPE_U8 : TYPE_INT; }

static int is_place(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE || (node_cfl[n] & C_BUILTIN)) return 0;
		int k = decls.v[d].kind;
		return k == D_LOCAL || k == D_PARAM || k == D_STATIC;
	}
	case N_FIELDX: case N_INDEX: case N_DEREF: return 1;
	}
	return 0;
}

/* the binding a place starts from, not crossing pointers; NONE if it crosses one */
static u32 place_root(u32 n) {
	for (;;) {
		switch (NK(n)) {
		case N_IDENT: return node_ref[n];
		case N_FIELDX: case N_INDEX:
			if (node_cfl[n] & C_AUTODEREF) return NONE;
			if (NK(n) == N_INDEX && TK(node_type[NA(n)]) == TY_PTR) return NONE;
			n = NA(n); continue;
		default: return NONE;
		}
	}
}

static int writable(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE) return 0;
		return (decls.v[d].flags & (DF_MUT | DF_LOOPCOPY)) == DF_MUT && !(node_cfl[n] & C_RO);   /* the copy of for mut x in a: no */
	}
	case N_FIELDX:
		if (node_cfl[n] & C_AUTODEREF) return types.v[node_type[NA(n)]].b != 0;
		return writable(NA(n));
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		TypeId ub = TK(bt) == TY_PTR ? types.v[bt].a : bt;
		TypeId st = unchecked_slice_inner(ub);
		if (st != NONE) ub = st;
		if (TK(ub) == TY_SLICE && types.v[ub].b != 1) return 0;   /* Slice[T]: read-only elements */
		if (TK(bt) == TY_PTR) return types.v[bt].b != 0 && TK(ub) != TY_STR;
		if (TK(bt) == TY_STR) return 0;
		return writable(NA(n));
	}
	case N_DEREF: return types.v[node_type[NA(n)]].b != 0;
	}
	return 0;
}

/* is this place in the x of `for mut x in a`? No writable place, yet its *mut are: it lends them like a let mut */
static int loop_copy_place(u32 n) {
	u32 root = place_root(n);
	return root != NONE && root < decls.n && (decls.v[root].flags & DF_LOOPCOPY) != 0;
}

/* a write that failed at the x of `for mut x in a`: does it reach a view or a container the copy holds (set x[i] = v
   on a []mut T), where a let mut of the copy would write, and not the copy's own bytes? */
static int loop_copy_view(u32 n) {
	for (; NK(n) == N_FIELDX || NK(n) == N_INDEX; n = NA(n))
		if (NK(n) == N_INDEX && TK(node_type[NA(n)]) != TY_FIXED) return 1;
	return 0;
}

/* a write that lands in the copy of `for mut x in a` (no writable place): say it is lost, or how to write the view */
static COLD void loop_copy_error(u32 tok, u32 place, const char *what) {
	u32 d = place_root(place);
	const char *nm = str_of(decls.v[d].name);
	if (loop_copy_view(place)) error_at(tok, "%s is the loop's copy and stays as it is: to write what it views, bind it first, let mut writable = %s", nm, nm);
	else error_at(tok, "%s is the loop's copy of an element: %s is lost. To write the element itself: for mut p in %s, set *p = ...",
		nm, what, (decls.v[d].flags & DF_LOOPCOPY_PTR) ? "mut a" : "&mut a");
}

/* the global let mut a place starts from, through fields, elements and pointers; NONE if none */
static u32 global_root(u32 n) {
	while (NK(n) == N_FIELDX || NK(n) == N_INDEX || NK(n) == N_DEREF) n = NA(n);
	if (NK(n) != N_IDENT && NK(n) != N_QUAL) return NONE;
	u32 d = node_ref[n];
	if (d == NONE || d >= decls.n || (node_cfl[n] & C_BUILTIN) || decls.v[d].kind != D_STATIC || !(decls.v[d].flags & DF_MUT)) return NONE;
	return d;
}

/* the ownership path a place names; exact = the place is the path itself.
   A narrowed local (C_NARROW) has no path of its own, so neither it nor its fields can be consumed. */
static u32 place_path(u32 n, int *exact) {
	*exact = 0;
	switch (NK(n)) {
	case N_IDENT: {
		u32 d = node_ref[n];
		if (d == NONE || (node_cfl[n] & (C_BUILTIN | C_NARROW))) return NONE;
		if (decls.v[d].kind != D_LOCAL && decls.v[d].kind != D_PARAM) return NONE;
		if (decls.v[d].aux == NONE) return NONE;
		*exact = 1;
		return decls.v[d].aux;
	}
	case N_FIELDX: {
		if (node_cfl[n] & (C_AUTODEREF | C_NARROW)) return NONE;
		int ex;
		u32 b = place_path(NA(n), &ex);
		if (b == NONE) return NONE;
		if (!ex) return b;
		StrId f = TOKSTR(NT(n));
		for (u32 c = b + 1; c < paths.v[b].end; c = paths.v[c].end) if (paths.v[c].name == f) { *exact = 1; return c; }
		return b;
	}
	}
	return NONE;
}

/* ---- stack addresses: &x of a local lives only as long as the function ----
   A pointer to a local may sit in other locals and be passed to calls, but it
   cannot be returned or stored anywhere that outlives the function. */
static int is_local_decl(u32 d) {
	if (d == NONE) return 0;
	int k = decls.v[d].kind;
	return k == D_LOCAL || k == D_PARAM;
}
/* is this place memory of the current function's stack frame? */
static int place_on_stack(u32 n) {
	switch (NK(n)) {
	case N_IDENT: return !(node_cfl[n] & C_BUILTIN) && is_local_decl(node_ref[n]);
	case N_MARK: return place_on_stack(NA(n));
	case N_FIELDX: return (node_cfl[n] & C_AUTODEREF) ? 0 : place_on_stack(NA(n));
	case N_INDEX: {   /* a [N]T is inline; Array, Map and String elements live in an arena */
		TypeId bt = node_type[NA(n)];
		return bt != NONE && TK(bt) == TY_FIXED && place_on_stack(NA(n));
	}
	}
	return !is_place(n);   /* taking the address of a value materializes a temporary in this frame */
}
/* the local a place starts from, or NONE */
static u32 place_local_root(u32 n) {
	for (;;) {
		switch (NK(n)) {
		case N_IDENT: return is_local_decl(node_ref[n]) ? node_ref[n] : NONE;
		case N_MARK: case N_FIELDX: case N_INDEX: n = NA(n); continue;
		}
		return NONE;
	}
}
/* does a value of this type hold a raw pointer? Used by keep_roots/narrow_mut_check (excludes Str). */
static int type_has_ptr(TypeId t) {
	if (type_cycle) return 0;   /* a type that contains itself has no end to walk; the program has its error */
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_PTR: case TY_SLICE: case TY_THREAD: return 1;   /* a thread holds its argument */
	case TY_OPT: case TY_FIXED: return type_has_ptr(ty->a);
	case TY_RESULT: return type_has_ptr(ty->a) || type_has_ptr(ty->b);
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_has_ptr(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* does a value of this type hold a pointer or Str view that could point into stack memory (e.g. fixed.slice().as_str())? */
static int type_has_stack_view(TypeId t) {
	if (type_cycle) return 0;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_PTR: case TY_SLICE: case TY_THREAD: case TY_STR: return 1;
	case TY_ARRAY: return TK(ty->a) == TY_THREAD;
	case TY_OPT: case TY_FIXED: return type_has_stack_view(ty->a);
	case TY_RESULT: return type_has_stack_view(ty->a) || type_has_stack_view(ty->b);
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_has_stack_view(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* does passing this type to a `mut` by-value parameter let the callee mutate caller-reachable storage?
   Covers *mut, []mut T, Array, Map, String, and any aggregate containing one. */
static int type_shares_mut(TypeId t) {
	if (t == NONE || type_cycle) return 0;
	Type *ty = &types.v[t];
	if (ty->flags & TF_HAS_MUT) return 1;
	switch (ty->kind) {
	case TY_ARRAY: case TY_MAP: case TY_STRING: return 1;
	case TY_OPT: case TY_FIXED: return type_shares_mut(ty->a);
	case TY_RESULT: return type_shares_mut(ty->a) || type_shares_mut(ty->b);
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_shares_mut(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* a constructor written as a literal, Ref(ship = p): its field values are at node_aux, in field order */
static int is_ctor_lit(u32 n) {
	return NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && node_type[n] != NONE && TK(node_type[n]) == TY_STRUCT;
}
/* The expressions whose value n is or holds, one step in: the arms of an if, a block's last expression, both
   sides of orelse, the elements of a literal, a constructor's fields, the argument of some, ok and error.
   Any other call is not assumed to hand an argument back. Calls f on each and ors the answers. */
typedef int SourceFn(u32 n, u32 tok);
static int value_sources(u32 n, SourceFn *f, u32 tok) {
	u32 a = NA(n), b = NB(n);
	int r = 0;
	switch (NK(n)) {
	case N_MARK: case N_ALLOC: case N_UNSAFE: case N_NAMED: return f(a, tok);
	case N_CAST: return f(b, tok);
	case N_BLOCK: {
		u32 last = b ? extra.v[a + b - 1] : NONE;
		return last != NONE && NK(last) == N_EXPRSTMT ? f(NA(last), tok) : 0;
	}
	case N_BLOCKEXPR: return extra.v[a] ? 0 : f(extra.v[a + 1], tok);
	case N_IF: return b == NONE ? 0 : f(extra.v[b], tok) | f(extra.v[b + 1], tok);
	case N_IFAS: return f(extra.v[b + 1], tok) | f(extra.v[b + 2], tok);
	case N_IFLET: return f(extra.v[a + 1], tok) | f(extra.v[a + 2], tok);
	case N_MATCH: for (u32 i = 0; i < extra.v[b + 1]; i++) r |= f(NA(extra.v[b + 2 + i]), tok); return r;
	case N_ORELSE: return f(a, tok) | f(extra.v[b + 2], tok);
	case N_ARRAYLIT: case N_ANONLIT: for (u32 i = 0; i < b; i++) r |= f(extra.v[a + i], tok); return r;
	case N_FIXEDLIT: for (u32 i = 0; i < extra.v[b + 1]; i++) r |= f(extra.v[b + 2 + i], tok); return r;
	case N_CALL: case N_DOTCALL:
		if (is_ctor_lit(n)) {
			for (u32 i = 0; i < types.v[node_type[n]].count; i++) r |= f(extra.v[node_aux[n] + i], tok);
			return r;
		}
		if (!(node_cfl[n] & C_BUILTIN) || b == NONE) return 0;
		if (node_ref[n] == BI_SOME)
			for (u32 i = 0; i < extra.v[b]; i++) r |= f(extra.v[b + 1 + i], tok);
		/* replace and take_value hand back what the place held (plain or dot-call) */
		else if (node_ref[n] == BI_REPLACE || node_ref[n] == BI_TAKE_VALUE) {
			u32 target = NK(n) == N_DOTCALL ? NA(n) : (extra.v[b] ? extra.v[b + 1] : NONE);
			while (target != NONE && (NK(target) == N_ADDR || NK(target) == N_MARK)) target = NA(target);
			if (target != NONE) r = f(target, tok);
		}
		return r;
	}
	return 0;
}
static int stack_source(u32 n, u32 tok);
/* a [N]T read as a []T, also inside a ?[]T or a []T | E: the view points at the array where it lies */
static int fixed_as_slice(u32 n) {
	if (!(node_cfl[n] & C_CONV) || node_type[n] == NONE || TK(node_type[n]) != TY_FIXED) return 0;
	TypeId to = conv_of(n);
	while (TK(to) == TY_OPT || TK(to) == TY_RESULT) to = types.v[to].a;
	return TK(to) == TY_SLICE;
}
/* is the buffer a view of r shares in this frame? r: what .slice is called on */
static int buffer_on_stack(u32 r, u32 tok) {
	while (NK(r) == N_ADDR || NK(r) == N_MARK) r = NA(r);
	TypeId t = node_type[r];
	if (t == NONE) return 0;
	TypeId cont = TK(t) == TY_PTR ? types.v[t].a : t;
	if (TK(cont) == TY_ARRAY) return 0;   /* even a pointer to a local Array header views its arena buffer */
	return (TK(t) == TY_FIXED && place_on_stack(r)) || stack_source(r, tok);
}
static int unchecked_slice_accessor(const Decl *fn) {
	return fn->mod == prelude_array_mod && (fn->name == intern_c("at") || fn->name == intern_c("at_mut"));
}
/* may this value hold the address of stack memory? */
static int stack_source(u32 n, u32 tok) {
	if (n == NONE) return 0;
	/* a value [N]T sits in a temporary of this frame */
	if (fixed_as_slice(n) && (!is_place(n) || place_on_stack(n))) return 1;
	switch (NK(n)) {
	case N_ADDR: return place_on_stack(NA(n)) || (node_cfl[n] & C_TEMP) || stack_source(NA(n), tok);   /* a temporary lives in the frame too */
	case N_IDENT: return !(node_cfl[n] & C_BUILTIN) && is_local_decl(node_ref[n]) && (decls.v[node_ref[n]].flags & DF_STACKPTR);
	case N_FIELDX: case N_INDEX: case N_DEREF: return stack_source(NA(n), tok);
	case N_CALL: case N_DOTCALL:
		if (node_type[n] == NONE || !type_has_stack_view(node_type[n])) return 0;
		if (node_cfl[n] & C_BUILTIN) {
			u32 bi = node_ref[n];
			if (bi == BI_SLICE || bi == BI_AS_STR || bi == BI_PTR || bi == BI_AS_BYTES || bi == BI_AS_BYTES_MUT) {
				u32 recv = NK(n) == N_DOTCALL ? NA(n) : (NB(n) != NONE && extra.v[NB(n)] ? extra.v[NB(n) + 1] : NONE);
				if (recv != NONE) return buffer_on_stack(recv, tok);
			} else if (bi == BI_GET || bi == BI_LAST) {
				u32 recv = NK(n) == N_DOTCALL ? NA(n) : (NB(n) != NONE && extra.v[NB(n)] ? extra.v[NB(n) + 1] : NONE);
				if (recv != NONE) return stack_source(recv, tok);
			} else if (bi == BI_THREAD_SPAWN && NB(n) != NONE && extra.v[NB(n)] >= 2) {
				return stack_source(extra.v[NB(n) + 2], tok);
			}
		} else if (node_ref[n] != NONE && node_aux[n] != NONE && decls.v[node_ref[n]].mod == prelude_array_mod) {
			/* UncheckedSlice and its accessors borrow the first argument's buffer just like slice. */
			Decl *fn = &decls.v[node_ref[n]];
			if (fn->kind == D_FN && (fn->name == intern_c("unchecked") || fn->name == intern_c("as_slice") ||
					unchecked_slice_accessor(fn))) {
				u32 recv = extra.v[node_aux[n]];
				if (recv != NONE) return buffer_on_stack(recv, tok);
			}
		}
		break;
	}
	return value_sources(n, stack_source, tok);
}
static int stack_addr(u32 n) { return stack_source(n, 0); }
/* a narrowed let mut, or a local a kept pointer may reach; the two lists meet at the end of the function */
typedef struct { u32 decl, tok; } DeclTok;
static VEC(DeclTok) narrowed_mut, kept_ptrs;

/* the locals whose address v may hold, when v is stored or lives on while a block runs */
static int keep_source(u32 v, u32 tok) {
	if (v == NONE) return 0;
	switch (NK(v)) {
	case N_ADDR: v = NA(v); break;
	case N_CALL: case N_DOTCALL: {
		TypeId t = node_type[v];
		if (t == NONE || !type_has_ptr(t)) return 0;
		if (is_ctor_lit(v)) return value_sources(v, keep_source, tok);
		/* a call that gives a pointer may give back any of its arguments */
		if (NK(v) == N_DOTCALL) keep_source(NA(v), tok);
		if (NB(v) != NONE) for (u32 i = 0; i < extra.v[NB(v)]; i++) keep_source(extra.v[NB(v) + 1 + i], tok);
		return 0;
	}
	default:
		if (!is_place(v)) return value_sources(v, keep_source, tok);
		if (!(node_cfl[v] & C_ADDR) && !fixed_as_slice(v)) return 0;   /* else a place passed to a *T parameter, or a [N]T viewed as []T */
	}
	if (!place_on_stack(v)) return 0;
	DeclTok k = {place_local_root(v), tok};
	if (k.decl != NONE) vpush(kept_ptrs, k);
	return 0;
}
static void keep_roots(u32 v, u32 tok) { keep_source(v, tok); }

/* place: where the value goes, or NONE for a return or a container element */
static void check_stack_escape(u32 val, TypeId t, u32 place, u32 tok) {
	if (t == NONE || !type_has_stack_view(t) || !stack_addr(val)) return;
	if (place != NONE && place_on_stack(place)) {
		keep_roots(val, tok);
		u32 r = place_local_root(place);
		if (r != NONE) decls.v[r].flags |= DF_STACKPTR;
		return;
	}
	error_at(tok, place == NONE ? "this points into a local variable, which ends with the function"
		: "a pointer into a local variable cannot be stored here: it would outlive the function");
}

/* does n originate from a read-only place (or read-only container .get()/.last()) that holds a *mut? */
static int ro_mut_source(u32 n, u32 tok) {
	if (n == NONE) return 0;
	if ((node_cfl[n] & C_RO) && is_place(n) && node_type[n] != NONE && (types.v[node_type[n]].flags & TF_HAS_MUT)) return 1;
	if ((NK(n) == N_CALL || NK(n) == N_DOTCALL) && (node_cfl[n] & C_BUILTIN)) {
		u32 bi = node_ref[n];
		if (bi == BI_GET || bi == BI_LAST) {
			u32 recv = NK(n) == N_DOTCALL ? NA(n) : (NB(n) != NONE && extra.v[NB(n)] ? extra.v[NB(n) + 1] : NONE);
			if (recv != NONE && (node_cfl[recv] & C_RO) && node_type[n] != NONE && (types.v[node_type[n]].flags & TF_HAS_MUT)) return 1;
		}
	}
	return value_sources(n, ro_mut_source, tok);
}

/* does n originate from a read-only place that shares mutable storage (for mut by-value parameters)? */
static int ro_shared_source(u32 n, u32 tok) {
	if (n == NONE) return 0;
	if ((node_cfl[n] & C_RO) && is_place(n) && node_type[n] != NONE && type_shares_mut(node_type[n])) return 1;
	if ((NK(n) == N_CALL || NK(n) == N_DOTCALL) && (node_cfl[n] & C_BUILTIN)) {
		u32 bi = node_ref[n];
		if (bi == BI_GET || bi == BI_LAST) {
			u32 recv = NK(n) == N_DOTCALL ? NA(n) : (NB(n) != NONE && extra.v[NB(n)] ? extra.v[NB(n) + 1] : NONE);
			if (recv != NONE && (node_cfl[recv] & C_RO) && node_type[n] != NONE && type_shares_mut(node_type[n])) return 1;
		}
	}
	return value_sources(n, ro_shared_source, tok);
}

/* does a non-place wrapper ({ x }, if c then a else b, a orelse b) yield a place that shares mutable storage? */
static int wrapped_mut_place(u32 n, u32 tok) {
	if (n == NONE) return 0;
	if (is_place(n)) return node_type[n] != NONE && type_shares_mut(node_type[n]);
	switch (NK(n)) {
	case N_MARK: case N_ALLOC: case N_UNSAFE: case N_NAMED: return wrapped_mut_place(NA(n), tok);
	case N_BLOCK: case N_BLOCKEXPR: case N_IF: case N_IFAS: case N_IFLET: case N_MATCH: case N_ORELSE:
		return value_sources(n, wrapped_mut_place, tok);
	}
	return 0;
}

static void check_launder(u32 n, TypeId t, u32 tok) {
	/* the place's own type: an error returned as T | E holds no *mut because T does */
	if (t != NONE && (types.v[t].flags & TF_HAS_MUT) && ro_mut_source(n, tok))
		error_at(tok, "read-only value cannot be stored as %s: it holds a *mut", type_str(t));
}

/* ---- conversions: widening, coercion, what a literal fits ---- */

static int widen_ok(TypeId from, TypeId to) {
	if (type_is_int(from) && type_is_int(to)) {
		int sf = type_is_signed(from), st2 = type_is_signed(to);
		if (sf == st2) return type_bits(to) >= type_bits(from);
		if (!sf && st2) return type_bits(to) > type_bits(from);
		return 0;
	}
	if (type_is_int(from) && type_is_float(to)) return TK(to) == TY_F64 || type_bits(from) <= 16;
	if (TK(from) == TY_F32 && TK(to) == TY_F64) return 1;
	return 0;
}

static int is_error_kind(TypeId t) { return (types.v[t].flags & TF_ERROR) || TK(t) == TY_ERRSET; }

/* A value converts to a T | E by itself: an error (or set) that widens to E becomes err, a value of T
   becomes ok. Errors are their own kind of type, so nothing is ambiguous, except when T is an error
   too: then ok and err stay written. Returns 1 for err, 2 for ok, 0 when it does not convert. */
static int convertible(TypeId from, TypeId to);
static int result_wrap(TypeId from, TypeId to) {
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_RESULT) return 0;
	if (is_error_kind(t->a)) return 0;
	if (is_error_kind(from)) return convertible(from, t->b) ? 1 : 0;
	return convertible(from, t->a) ? 2 : 0;
}

/* an error type anywhere inside: *mut <error>, ?<error>; the error is already reported */
static int type_has_bad(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_BAD: return 1;
	case TY_PTR: case TY_ARRAY: case TY_OPT: case TY_SLICE: case TY_FIXED: return type_has_bad(ty->a);
	case TY_MAP: case TY_RESULT: return type_has_bad(ty->a) || type_has_bad(ty->b);
	default: return 0;
	}
}

/* A read-only view can drop write access from a pointer element without changing its layout.
   A writable view can replace elements in the source, so its element type must match exactly. */
static int slice_elem_matches(TypeId elem, TypeId slice) {
	TypeId want = types.v[slice].a;
	return elem == want || (!types.v[slice].b && TK(elem) == TY_PTR && types.v[elem].b == 1 &&
		TK(want) == TY_PTR && !types.v[want].b && types.v[elem].a == types.v[want].a);
}

/* &mut buf is a []mut T: a *mut to an Array, a [N]T or a []mut T of exactly T, plain T (an own element
   written through the view would drop the one it replaces) */
static NOINLINE int mut_ptr_to_view(TypeId from, TypeId to) {
	if (!types.v[from].b || types.v[to].b != 1) return 0;
	TypeId src = types.v[from].a;
	int k = TK(src);
	if (k != TY_ARRAY && k != TY_FIXED && !(k == TY_SLICE && types.v[src].b == 1)) return 0;
	return types.v[src].a == types.v[to].a && !type_is_own(types.v[to].a);
}

static int convertible(TypeId from, TypeId to) {
	if (from == to) return 1;
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_NEVER || f->kind == TY_BAD || t->kind == TY_BAD) return 1;
	/* a *fn widens to one with more marks: *fn to *#unsafe fn or *#alloc fn, never back */
	if (f->kind == TY_FNPTR && t->kind == TY_FNPTR && !(f->flags & ~t->flags & (TF_ALLOC | TF_UNSAFE)) && f->count == t->count && f->b == t->b) {
		for (u32 i = 0; i < f->count; i++)
			if (tfields.v[f->fields+i].type != tfields.v[t->fields+i].type || tfields.v[f->fields+i].offset != tfields.v[t->fields+i].offset)
				return 0;
		return 1;
	}
	if (type_is_num(from) && type_is_num(to)) return widen_ok(from, to);
	if ((f->flags & TF_VARIANT) && f->a == to) return 1;
	if (t->kind == TY_ERRSET && ((f->flags & TF_ERROR) || f->kind == TY_ERRSET)) return errset_contains(to, from);
	/* ?*mut T reads as ?*T, as *mut T reads as *T: both are the pointer */
	if (t->kind == TY_OPT && f->kind == TY_OPT) {
		/* ?Small is a ?Big when Big holds Small, as Small is a Big */
		if (is_error_kind(f->a) && is_error_kind(t->a)) return convertible(f->a, t->a);
		return type_opt_niche(from) && type_opt_niche(to) && TK(f->a) == TK(t->a) && convertible(f->a, t->a);
	}
	if (t->kind == TY_OPT) { if (f->kind == TY_NONE_LIT) return 1; return convertible(from, t->a); }
	/* int or Small is an int or Big when Big holds Small: the error side widens, the value side stays */
	if (t->kind == TY_RESULT && f->kind == TY_RESULT) return f->a == t->a && is_error_kind(f->b) && convertible(f->b, t->b);
	if (t->kind == TY_RESULT) return result_wrap(from, to) != 0 || TK(t->b) == TY_BAD;   /* an error side that failed: reported at the signature */
	if (f->kind == TY_STRING && t->kind == TY_STR) return 1;
	if (t->kind == TY_SLICE && !t->b && (f->kind == TY_ARRAY || f->kind == TY_FIXED || f->kind == TY_SLICE) &&
			slice_elem_matches(f->a, to)) return 1;
	if (f->kind == TY_PTR && t->kind == TY_PTR && f->a == t->a && f->b && !t->b) return 1;
	if (f->kind == TY_PTR && t->kind == TY_SLICE && mut_ptr_to_view(from, to)) return 1;
	return type_has_bad(from) || type_has_bad(to);   /* *mut <error>: reported already, no second error */
}

/* a literal stored into a ?T is most often a leftover sentinel (-1, ""), which would be a value: it says some(..) */
static NOINLINE int lit_into_opt(u32 n, TypeId to, u32 tok) {
	switch (NK(n)) {
	case N_STR: case N_CHAR: case N_BOOL: break;
	default: if (!is_lit(n)) return 0;
	}
	error_at(tok, "a bare %s does not convert to %s: write some(%s), or none when it means no value", arg_text(n), type_str(to), arg_text(n));
	return 1;
}

static COLD const char *bare_list_text(u32 lit);
static int coerce(u32 n, TypeId from, TypeId to, u32 tok) {
	if (to == NONE || from == to) return 1;
	if (convertible(from, to)) {
		if (TK(to) == TY_OPT && TK(from) != TY_OPT && n != NONE && lit_into_opt(n, to, tok)) return 0;
		/* n is NONE for the missing else of an if used as a value: reported, and nothing to convert */
		if (n != NONE && TK(from) != TY_NEVER && TK(from) != TY_BAD && TK(to) != TY_BAD) conv_set(n, to);
		return 1;
	}
	Type *f = &types.v[from], *t = &types.v[to];
	if (type_is_num(from) && type_is_num(to))
		error_at(tok, "%s to %s %s: write %s(%s), which checks the conversion and panics when it does not fit; #cast(%s, value) converts without the check, #bitcast reinterprets bits",
			type_str(from), type_str(to), type_is_float(from) && type_is_int(to) ? "loses precision" : "may lose information",
			type_str(to), arg_text(n), type_str(to));
	else if (f->kind == TY_PTR && t->kind == TY_PTR && !f->b && t->b &&
			(f->a == t->a || (TK(f->a) == TY_SLICE && TK(t->a) == TY_SLICE && types.v[f->a].a == types.v[t->a].a)))
		error_at(tok, "*T does not convert to *mut T");
	else if (type_is_int(from) && t->kind == TY_ENUM) error_at(tok, "%s does not convert to %s", type_str(from), type_str(to));
	else if (t->kind == TY_ERRSET && (f->flags & TF_ERROR)) error_at(tok, "%s is not in %s", type_str(from), type_str(to));
	else if (t->kind == TY_RESULT && is_error_kind(from) && !is_error_kind(t->a)) error_at(tok, "%s is not in %s", type_str(from), type_str(t->b));
	else if (t->kind == TY_OPT && is_error_kind(t->a) && (is_error_kind(from) || (f->kind == TY_OPT && is_error_kind(f->a))))
		error_at(tok, "%s is not in %s", type_str(is_error_kind(from) ? from : f->a), type_str(t->a));
	else if (f->kind == TY_NONE_LIT && type_void_result(to))
		error_at(tok, "none is for ?T; to succeed in %s, write a bare return or reach the end", type_str(to));
	else if (f->kind == TY_NONE_LIT) error_at(tok, "none needs an optional type, not %s", type_str(to));
	else if (n != NONE && NK(n) == N_ADDR && f->kind == TY_PTR && t->kind == TY_SLICE && !t->b &&
			(TK(f->a) == TY_ARRAY || TK(f->a) == TY_FIXED || TK(f->a) == TY_SLICE)) {
		/* a []T takes the array, the list or the view as it is */
		const char *list = bare_list_text(NA(n));
		if (list) error_at(tok, "expected []%s, found %s: drop the & and the %s, write %s", type_str(t->a), type_str(from), type_str(f->a), list);
		else error_at(tok, "expected []%s, found %s: drop the &, write %s", type_str(t->a), type_str(from), arg_text(n));
	}
	else if (t->kind == TY_STR && (f->kind == TY_ARRAY || f->kind == TY_SLICE || f->kind == TY_FIXED) && f->a == TYPE_U8)
		error_at(tok, "expected Str, found %s: write Str.from_bytes(%s)", type_str(from), arg_text(n));
	else if ((f->kind == TY_STR || f->kind == TY_STRING) && t->kind == TY_ARRAY && t->a == TYPE_U8)
		error_at(tok, "expected Array[u8], found %s: write clone(mut allocator, %s.as_bytes())", type_str(from), arg_text(n));
	else if (f->kind == TY_SLICE && t->kind == TY_ARRAY && f->a == t->a)
		error_at(tok, "expected %s, found %s: clone(mut allocator, %s) makes an Array, resize(&mut a, n) shortens one",
			type_str(to), type_str(from), arg_text(n));
	else if ((f->kind == TY_ARRAY || f->kind == TY_SLICE || f->kind == TY_FIXED) && t->kind == TY_SLICE && t->b == 1 && f->a == t->a) {
		const char *x = n != NONE && is_place(n) ? arg_text(n) : "a";
		error_at(tok, "expected %s, found %s: a writable view of all of it is &mut %s, of a part mut %s.slice(i, j)", type_str(to), type_str(from), x, x);
	}
	else if (f->kind == TY_PTR && t->kind == TY_SLICE && t->b == 1 && type_is_own(t->a) && slice_elem_of(f->a) == t->a)
		error_at(tok, "no view of own elements: %s is own", type_str_bare(t->a));
	else if (f->kind == TY_PTR && !f->b && t->kind == TY_SLICE && t->b == 1 && slice_elem_of(f->a) == t->a)
		error_at(tok, "expected %s, found %s: a read-only pointer gives no writable view, write &mut", type_str(to), type_str(from));
	else {
		const char *want, *got;
		type_str_pair(to, from, &want, &got);
		error_at(tok, "expected %s, found %s", want, got);
	}
	return 0;
}

static int fits(u64 v, TypeId t, int neg) {
	if (type_is_float(t)) return 1;
	int bits = type_bits(t);
	if (type_is_signed(t)) {
		if (neg) return bits == 64 ? v <= (1ull << 63) : v <= (1ull << (bits - 1));
		return bits == 64 ? v <= (u64)INT64_MAX : v < (1ull << (bits - 1));
	}
	if (neg) return v == 0;
	return bits == 64 ? 1 : v < (1ull << bits);
}

static TypeId lit_target(TypeId exp) {
	if (exp == NONE) return NONE;
	if (TK(exp) == TY_OPT) exp = types.v[exp].a;
	return type_is_num(exp) ? exp : NONE;
}

static TypeId check_int_lit(u32 n, TypeId exp, int neg) {
	u64 v = nums.v[NA(n)];
	TypeId t = lit_target(exp);
	if (t == NONE) t = TYPE_INT;
	if (!fits(v, t, neg)) error_at(NT(n), "%s%llu does not fit %s", neg ? "-" : "", (unsigned long long)v, type_str(t));
	return set_type(n, t);
}

/* ---- folding untyped constants ---- */

/* An untyped integer constant on its way to a value: a two's complement 128-bit number in two
   limbs, as not every C compiler has __int128. A value kept has a magnitude under 2^64 (cint_ok,
   or the negation of one), so sums reach 2^65 at most and products are checked in 64 bits first. */
typedef struct { u64 lo, hi; } i128;
typedef struct { double d; i128 i; } CVal;
static i128 i128_of(u64 lo, u64 hi) { i128 r = {lo, hi}; return r; }
static int i128_neg_p(i128 a) { return (i64)a.hi < 0; }
static i128 i128_not(i128 a) { return i128_of(~a.lo, ~a.hi); }
static i128 i128_add(i128 a, i128 b) { u64 lo = a.lo + b.lo; return i128_of(lo, a.hi + b.hi + (lo < a.lo)); }
static i128 i128_neg(i128 a) { return i128_add(i128_not(a), i128_of(1, 0)); }
static i128 i128_sub(i128 a, i128 b) { return i128_add(a, i128_neg(b)); }
static int i128_zero_p(i128 a) { return !a.lo && !a.hi; }
static int i128_lt(i128 a, i128 b) { return (i64)a.hi < (i64)b.hi || (a.hi == b.hi && a.lo < b.lo); }
static u64 i128_mag(i128 a) { return i128_neg_p(a) ? i128_neg(a).lo : a.lo; }   /* |a|, which fits */
static i128 i128_sign(i128 m, int neg) { return neg ? i128_neg(m) : m; }
static i128 i128_shl(i128 a, int n) { return n ? i128_of(a.lo << n, (a.hi << n) | (a.lo >> (64 - n))) : a; }   /* 0 <= n < 64 */
static i128 i128_sar(i128 a, int n) { return n ? i128_of((a.lo >> n) | (a.hi << (64 - n)), (u64)((i64)a.hi >> n)) : a; }

/* -2^63 to 2^64 - 1: what some integer type can hold */
static int cint_ok(i128 v) { return v.hi == 0 || (v.hi == UINT64_MAX && (i64)v.lo < 0); }
static void cprint(char *buf, i128 v) {
	snprintf(buf, 32, "%s%llu", i128_neg_p(v) ? "-" : "", (unsigned long long)i128_mag(v));
}
/* a float constant must be finite and fit its type */
static int float_fits(double d, TypeId t) {
	if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308) return 0;
	/* 3.4028235677973366e38 is the midpoint past the largest f32: it and beyond round to infinity */
	return TK(t) != TY_F32 || (d < 3.4028235677973366e38 && d > -3.4028235677973366e38);
}

/* Evaluate an untyped constant in the domain of its type: floats (fl) or integers.
   Returns 0 ok, 1 not foldable (the ordinary check reports it), 2 error reported. */
static int const_eval(u32 n, int fl, TypeId t, CVal *r) {
	switch (NK(n)) {
	case N_INT: case N_CHAR: {
		u64 v = nums.v[NA(n)];
		if (fl) r->d = (double)v; else r->i = i128_of(v, 0);
		return 0;
	}
	case N_FLOAT:
		if (!fl) return 1;
		memcpy(&r->d, &nums.v[NA(n)], 8);
		return 0;
	case N_UN: {
		CVal a;
		int s = const_eval(NA(n), fl, t, &a);
		if (s) return s;
		if (NX(n) == T_MINUS) { if (fl) r->d = -a.d; else r->i = i128_neg(a.i); return 0; }
		if (fl) return 1;
		/* ~ keeps the width of an unsigned type: ~0 is the largest u8 for u8 */
		r->i = i128_not(a.i);
		if (!type_is_signed(t)) r->i = i128_of(r->i.lo & (type_bits(t) == 64 ? UINT64_MAX : (((u64)1 << type_bits(t)) - 1)), 0);
		return 0;
	}
	case N_BIN: {
		int op = NX(n);
		CVal a, b;
		int s = const_eval(NA(n), fl, t, &a);
		if (s) return s;
		s = const_eval(NB(n), op == T_SHL || op == T_SHR ? 0 : fl, t, &b);
		if (s) return s;
		if (fl) {
			switch (op) {
			case T_PLUS: r->d = a.d + b.d; break;
			case T_MINUS: r->d = a.d - b.d; break;
			case T_STAR: r->d = a.d * b.d; break;
			case T_SLASH: r->d = a.d / b.d; break;
			default: return 1;
			}
			/* 1.0 / 0.0 is infinity at run time, as it always was: not folded */
			return float_fits(r->d, TYPE_F64) ? 0 : 1;
		}
		i128 v = i128_of(0, 0);
		u64 ua = i128_mag(a.i), ub = i128_mag(b.i);
		int na = i128_neg_p(a.i), nb = i128_neg_p(b.i);
		switch (op) {
		case T_PLUS: v = i128_add(a.i, b.i); break;
		case T_MINUS: v = i128_sub(a.i, b.i); break;
		case T_STAR:
			if (ua && ub > UINT64_MAX / ua) { error_at(NT(n), "constant overflows 64 bits"); return 2; }
			v = i128_sign(i128_of(ua * ub, 0), na != nb); break;
		case T_SLASH: case T_PERCENT:
			if (i128_zero_p(b.i)) { error_at(NT(n), "division by zero in a constant"); return 2; }
			/* as C divides: the quotient truncates, the remainder takes the sign of a */
			v = op == T_SLASH ? i128_sign(i128_of(ua / ub, 0), na != nb) : i128_sign(i128_of(ua % ub, 0), na); break;
		case T_AMP: v = i128_of(a.i.lo & b.i.lo, a.i.hi & b.i.hi); break;
		case T_PIPE: v = i128_of(a.i.lo | b.i.lo, a.i.hi | b.i.hi); break;
		case T_CARET: v = i128_of(a.i.lo ^ b.i.lo, a.i.hi ^ b.i.hi); break;
		case T_SHL: case T_SHR:
			if (nb || b.i.hi || b.i.lo > 63) { error_at(NT(n), "a shift count must be 0 to 63"); return 2; }
			/* a << 63 stays under 2^127 for |a| < 2^64: the check that follows is what catches it */
			v = op == T_SHL ? i128_shl(a.i, (int)b.i.lo) : i128_sar(a.i, (int)b.i.lo);
			break;
		}
		if (!cint_ok(v)) { error_at(NT(n), "constant overflows 64 bits"); return 2; }
		r->i = v;
		return 0;
	}
	}
	return 1;
}

/* A constant expression made only of literals folds to one value of the type its context
   asks for (a number type), else f64 if it has a float literal, else int. The value must
   fit that type. gen emits the folded value instead of the operations. */
static int fold_const(u32 n, TypeId exp, TypeId *out) {
	if (!is_lit(n)) return 0;
	if (NK(n) == N_UN && NX(n) == T_MINUS && (NK(NA(n)) == N_INT || NK(NA(n)) == N_FLOAT)) return 0;
	TypeId t = lit_target(exp);
	int has_float = lit_has_float(n);
	if (t == NONE || (has_float && !type_is_float(t))) t = lit_default(n);
	int fl = type_is_float(t);
	CVal v;
	int s = const_eval(n, fl, t, &v);
	if (s == 1) return 0;
	if (s == 0) {
		char buf[32];
		if (fl) {
			if (!float_fits(v.d, t)) { snprintf(buf, sizeof buf, "%g", v.d); error_at(NT(n), "%s does not fit %s", buf, type_str(t)); s = 2; }
			else if (TK(t) == TY_F32) v.d = (double)(float)v.d;
		} else if (!fits(i128_mag(v.i), t, i128_neg_p(v.i))) {
			cprint(buf, v.i);
			error_at(NT(n), "%s does not fit %s", buf, type_str(t));
			s = 2;
		}
	}
	u64 bits = 0;
	if (s == 0) { if (fl) memcpy(&bits, &v.d, 8); else bits = v.i.lo; }
	vpush(nums, bits);
	node_aux[n] = nums.n - 1;
	node_cfl[n] |= C_FOLD;
	*out = set_type(n, t);
	return 1;
}

/* ---- narrowing: a place known to hold one variant ---- */

static void narrow_lookup(u32 n) {
	for (u32 i = narrows.n; i-- > 0;) {
		Narrow *w = &narrows.v[i];
		if (w->why || node_ref[n] != node_ref[w->place]) continue;
		node_type[n] = w->vt;
		node_cfl[n] |= C_NARROW;
		node_aux[n] = w->off << 20;
		return;
	}
}

enum { NW_FIELD = 1, NW_ELEM, NW_GLOBAL, NW_BEHIND, NW_PTR };
/* 0 when if x as V can narrow x: a local or by-value parameter that holds the enum itself */
static int narrow_why(u32 x, int via_ptr) {
	int top = NK(x) == N_FIELDX ? NW_FIELD : NW_ELEM;
	for (u32 a = x;; a = NA(a)) {
		if (NK(a) == N_IDENT || NK(a) == N_QUAL) {
			if (node_ref[a] < decls.n && decls.v[node_ref[a]].kind == D_STATIC) return NW_GLOBAL;
			return a != x ? top : via_ptr ? NW_PTR : 0;
		}
		if (NK(a) == N_DEREF || via_ptr) return NW_BEHIND;
		if (NK(a) != N_FIELDX && NK(a) != N_INDEX) return top;
		TypeId bt = node_type[NA(a)];
		if (bt != NONE && TK(bt) == TY_PTR) return NW_BEHIND;
	}
}

/* a and b name the same place, written the same way */
static int same_place(u32 a, u32 b) {
	if (NK(a) != NK(b)) return 0;
	switch (NK(a)) {
	case N_IDENT: case N_QUAL: return node_ref[a] == node_ref[b];
	case N_INT: return nums.v[NA(a)] == nums.v[NA(b)];
	case N_FIELDX: return TOKSTR(NT(a)) == TOKSTR(NT(b)) && same_place(NA(a), NA(b));
	case N_INDEX: return same_place(NA(a), NA(b)) && same_place(NB(a), NB(b));
	case N_DEREF: case N_ADDR: case N_MARK: return same_place(NA(a), NA(b));
	case N_DOTCALL: return extra.v[NB(a)] == 1 && extra.v[NB(b)] == 1 && same_place(NA(a), NA(b)) && same_place(extra.v[NB(a) + 1], extra.v[NB(b) + 1]);
	}
	return 0;
}

/* reaching into the payload of a place that if x as did not narrow: say why and how to narrow a copy */
static COLD int narrow_refused(u32 base, u32 tok) {
	for (u32 i = narrows.n; i-- > 0;) {
		Narrow *w = &narrows.v[i];
		if (!w->why || !same_place(base, w->place)) continue;
		if (w->said) return 1;
		w->said = 1;
		const char *bt = node_str(base, 0, "it");
		static const char *what[] = {"", "is a field", "is an element", "is a global",
			"is reached through a pointer, and a write through another pointer may change it",
			"is a pointer, and a write through another pointer may change what it points at"};
		char x[200], v[200];
		snprintf(x, sizeof x, w->why == NW_PTR ? "*%s" : "%s", bt);
		const char *k = bt[0] == 'k' && (!bt[1] || bt[1] == '.' || bt[1] == '[') ? "k2" : "k";
		snprintf(v, sizeof v, w->all ? "%s.{ ... }" : "%s { ... }", type_str_bare(w->all ? w->u : w->vt));
		if (type_is_own(node_type[base]))
			error_at(tok, "%s %s; narrowing works on a local, and an own value moves: write let own %s = mem::replace(&mut %s, own ...), then if own %s as %s",
				bt, what[w->why], k, x, k, v);
		else
			error_at(tok, "%s %s; narrowing works on a local: write if let %s = %s as %s (set %s = %s to write it back)",
				bt, what[w->why], k, x, v, x, k);
		return 1;
	}
	return 0;
}

static int is_user_type(TypeId t);

/* ---- a container a for loop iterates keeps its shape while the body runs ----
   The loop reads the container again at each step, so the body may write its elements (set xs[i] = v, set *p = v)
   but not the container: no set of it, no &mut or mut of it, no set m[k] = v, which may insert. The same holds for a
   place that contains it, s while s.items is iterated. An own move needs no rule here: the loop's state check
   refuses one the loop could go on after. Not seen: a write through another pointer to the container, and one a
   function makes that gets the struct around it as mut p. */
enum { STEP_FIELD, STEP_INDEX, STEP_DEREF };
typedef struct { u32 root, n; struct { u32 kind, v; } step[16]; } PlaceSteps;   /* v: the field's name or the index node */

static int add_step(PlaceSteps *p, u32 kind, u32 v) {
	if (p->n == 16) return 0;
	p->step[p->n].kind = kind; p->step[p->n++].v = v;
	return 1;
}
/* the binding a place starts from and the steps to it, pointers crossed included; 0 when a call is on the way */
static int place_steps(u32 n, PlaceSteps *p) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL:
		if (!is_place(n)) return 0;
		p->root = node_ref[n]; p->n = 0;
		return 1;
	case N_DEREF: return place_steps(NA(n), p) && add_step(p, STEP_DEREF, 0);
	case N_FIELDX: case N_INDEX: {
		if (!place_steps(NA(n), p)) return 0;
		TypeId base = node_type[NA(n)];
		if (base != NONE && TK(base) == TY_PTR && !add_step(p, STEP_DEREF, 0)) return 0;
		return NK(n) == N_FIELDX ? add_step(p, STEP_FIELD, TOKSTR(NT(n))) : add_step(p, STEP_INDEX, NB(n));
	}
	}
	return 0;
}

/* set place = v; &mut place; mut p, a pointer passed on; either of the two given for a []mut T, which writes elements only */
enum { CHANGE_SET, CHANGE_LEND, CHANGE_RELEND, CHANGE_ELEMENTS };
static u32 lends_elements = NONE;   /* the argument being checked only gives access to elements: get_ptr's map, a []mut T */

static COLD void source_changed(u32 place, u32 source, u32 tok) {
	const char *changed = xstrdup(arg_text(place)), *iterated = xstrdup(arg_text(source));
	TypeId t = node_type[source];
	if (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
	const char *fix = t != NONE && TK(t) == TY_MAP ? "collect the changes and make them after the loop" :
		"collect the changes and make them after the loop, or loop over an index";
	if (!strcmp(changed, iterated)) error_at(tok, "cannot change %s while for iterates it: %s", changed, fix);
	else error_at(tok, "cannot change %s while for iterates %s: %s", changed, iterated, fix);
	free((char *)changed); free((char *)iterated);
}
/* the body of a for changes place: refused when an enclosing for iterates it or something in it */
static NOINLINE void check_source_change(u32 place, int how, u32 tok) {
	PlaceSteps changed, source;
	int known = 0;
	for (u32 i = loops.n; i-- > 0;) {
		if (loops.v[i].source == NONE || loops.v[i].leaving) continue;
		if (!known && !place_steps(place, &changed)) return;
		if (!known && how != CHANGE_SET && TK(node_type[place]) == TY_PTR && !add_step(&changed, STEP_DEREF, 0)) return;
		known = 1;
		u32 from = loops.v[i].source;
		if (!place_steps(from, &source) || source.root != changed.root) continue;
		if (TK(node_type[from]) == TY_PTR && !add_step(&source, STEP_DEREF, 0)) continue;
		if (changed.n > source.n) continue;
		u32 k = 0;
		for (; k < changed.n && source.step[k].kind == changed.step[k].kind; k++) {
			u32 a = source.step[k].v, b = changed.step[k].v;
			if (source.step[k].kind == STEP_INDEX ? !same_place(a, b) : a != b) break;
		}
		if (k < changed.n) continue;
		/* an element that holds what is iterated, grid[0] in grid, can still be replaced */
		if (how == CHANGE_ELEMENTS && k == source.n) continue;
		/* set p = q moves the pointer; the container it pointed at stays as it is */
		if (how == CHANGE_SET) while (k < source.n && source.step[k].kind != STEP_DEREF) k++;
		if (how == CHANGE_SET && k < source.n) continue;
		/* f(mut app) while app.rows is iterated: every helper of a program takes its state so, and few change rows */
		if (how == CHANGE_RELEND && k < source.n && is_user_type(node_type[place])) continue;
		source_changed(place, from, tok);
		return;
	}
}

static void use_place(u32 n) {
	if (suppress_use) return;
	int ex; u32 p = place_path(n, &ex);
	if (p != NONE) path_use(p, ex, NT(n));
}

/* ---- identifiers and fields ---- */

static TypeId static_type(u32 d);

/* the *fn type of a plain function's signature */
static TypeId fnptr_of_fn(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	TypeId pt[64]; u8 own[64];
	u32 np = s->np > 64 ? 64 : s->np;
	for (u32 i = 0; i < np; i++) { pt[i] = sparams.v[s->pstart + i].type; own[i] = type_is_own(pt[i]) ? 1 : sparams.v[s->pstart + i].mut ? 2 : 0; }
	return fnptr_intern(np, pt, own, s->ret, s->is_alloc, s->is_unsafe);
}

/* a function's name used as a value: its address, of type *fn(...). Only a plain function has one. */
static u32 fn_instance_for_pointer(u32 d, TypeId expected, u32 tok);
static TypeId fn_value(u32 n, u32 d, TypeId exp) {
	if (is_hook_decl(d)) {
		error_at(NT(n), "take the address of an implementation of %s, or call the #decl directly", str_of(decls.v[d].name));
		return set_type(n, TYPE_BAD);
	}
	/* A generic function name has no concrete type until the outer call binds its parameters. */
	if (err_peeking && exp == NONE && (decls.v[d].flags & DF_GENERIC)) return set_type(n, TYPE_BAD);
	if ((decls.v[d].flags & (DF_GENERIC | DF_INLINE | DF_BUILTIN)) == DF_GENERIC && exp != NONE && TK(exp) == TY_FNPTR) {
		d = fn_instance_for_pointer(d, exp, NT(n));
		if (d == NONE) return set_type(n, TYPE_BAD);
	}
	mark_fn_used(d);
	Decl *dd = &decls.v[d];
	const char *why = NULL;
	if (dd->kind == D_EXTERN) why = "%s is an extern: a C function has no address here";
	else if (dd->flags & DF_BUILTIN) why = "%s is a builtin function, call it";
	else if (dd->flags & DF_INLINE) why = "%s is an inline function and has no address";
	else if (dd->flags & DF_GENERIC) why = "%s is generic: write a function that calls one instance";
	if (why) { error_at(NT(n), why, str_of(dd->name)); return set_type(n, TYPE_BAD); }
	node_ref[n] = d;
	node_cfl[n] |= C_FNADDR;
	/* a callback's parameters are the *fn type's: unused ones are no finding */
	dd->flags |= DF_FIXEDSIG;
	if (dd->flags & DF_INSTANCE) { Inst *fi = fn_inst_of(d); if (fi) decls.v[fi->decl].flags |= DF_FIXEDSIG; }
	return set_type(n, fnptr_of_fn(d));
}

/* A use of a static. One declared without a type from a number literal (or literals joined by
   arithmetic) is an untyped constant: like the literal itself it takes the type its use asks for, and
   is folded there. So math::PI is an f32 where an f32 is wanted. */
static TypeId static_use(u32 n, u32 d, TypeId exp) {
	mark_fn_used(d);   /* named: lint_unused_decls need not look for it */
	TypeId t = static_type(d);
	Decl *dd = &decls.v[d];
	node_ref[n] = d;
	u32 init = NA(dd->node);
	if (node_cfl[init] & C_STATIC_LITERAL) node_cfl[n] |= C_STATIC_LITERAL;
	TypeId want = exp != NONE ? lit_target(exp) : NONE;
	if (want == NONE && type_is_num(t)) want = t;
	if ((dd->flags & DF_RO) && NB(dd->node) == NONE && want != NONE && type_is_num(t) && is_lit(init)) {
		int fl = type_is_float(want);
		CVal v;
		if (!(lit_has_float(init) && !fl) && const_eval(init, fl, want, &v) == 0) {
			char buf[32];
			if (fl) {
				if (!float_fits(v.d, want)) { snprintf(buf, sizeof buf, "%g", v.d); error_at(NT(n), "%s does not fit %s", buf, type_str(want)); }
				else if (TK(want) == TY_F32) v.d = (double)(float)v.d;
			} else if (!fits(i128_mag(v.i), want, i128_neg_p(v.i))) {
				cprint(buf, v.i);
				error_at(NT(n), "%s does not fit %s", buf, type_str(want));
			}
			u64 bits = 0;
			if (fl) memcpy(&bits, &v.d, 8); else bits = v.i.lo;
			vpush(nums, bits);
			node_aux[n] = nums.n - 1;
			node_cfl[n] |= C_FOLD;
			return set_type(n, want);
		}
	}
	if ((dd->flags & DF_RO) || !global_ok) { node_cfl[n] |= C_RO; t = type_strip_mut(t); }
	else node_cfl[n] &= ~C_RO;   /* a peek may have checked it unmarked first */
	set_type(n, t);
	return node_type[n];
}

/* a bare name neither a local nor the module's: a use's, or an error. Out of check_ident's way */
static COLD TypeId ident_missing(u32 n, TypeId exp) {
	StrId name = NA(n);
	if (!strcmp(str_of(name), "null")) { error_at(NT(n), "there is no null: write none for an optional"); return set_type(n, TYPE_BAD); }
	for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) {
		error_at(NT(n), "%s is a builtin function, call it", str_of(name)); return set_type(n, TYPE_BAD);
	}
	u32 d = parsed_use ? use_lookup(cur_mod, name, NT(n)) : NONE;
	if (d == NONE) {
		error_code_at(NT(n), DCODE_UNKNOWN_NAME, name, "unknown name %s%s", str_of(name), did_you_mean(name, NEAR_VALUE, cur_mod));
		return set_type(n, TYPE_BAD);
	}
	node_ref[n] = d;
	if (decls.v[d].kind == D_STATIC) return static_use(n, d, exp);
	if (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN) return fn_value(n, d, exp);
	error_at(NT(n), "%s is a type", str_of(name));
	return set_type(n, TYPE_BAD);
}

static ALWAYS_INLINE TypeId check_ident(u32 n, TypeId exp) {
	StrId name = NA(n);
	u32 d = lookup_local(name);
	if (d == NONE) d = module_lookup(cur_mod, name);
	if (d == NONE) return ident_missing(n, exp);
	node_ref[n] = d;
	Decl *dd = &decls.v[d];
	switch (dd->kind) {
	case D_LOCAL: case D_PARAM: {
		dd->flags |= DF_READ;
		if (TK(dd->type) == TY_TEXT && text_node != n) {
			error_at(NT(n), "#text can only be passed to a text consumer, not stored, returned or compared");
			return set_type(n, TYPE_BAD);
		}
		if (TK(dd->type) == TY_BLOCK) { error_at(NT(n), "%s is a #block and cannot be stored", str_of(name)); return set_type(n, TYPE_BAD); }
		/* the _ of if let _ = save() exists for the editor only: it has no storage */
		if (UNLIKELY(dd->type == TYPE_NOTHING)) { error_at(NT(n), "%s has no value", str_of(name)); return set_type(n, TYPE_BAD); }
		TypeId t = dd->type;
		if (dd->flags & DF_CONSTBUF) node_cfl[n] |= C_STATIC_LITERAL;
		/* A pointer parameter has a read-only binding but retains its declared pointee mutability. */
		if ((dd->flags & DF_RO) && !(dd->kind == D_PARAM && (TK(t) == TY_PTR || type_opt_niche(t)))) {
			node_cfl[n] |= C_RO;
			t = type_strip_mut(t);
		}
		set_type(n, t);
		narrow_lookup(n);
		use_place(n);
		return node_type[n];
	}
	case D_STATIC: return static_use(n, d, exp);
	case D_FN: case D_EXTERN: if (UNLIKELY(dd->shared) && shared_value(n, d)) return TYPE_BAD; return fn_value(n, d, exp);
	case D_TYPE: error_at(NT(n), "%s is a type", str_of(name)); break;
	case D_IMPORT: if (!import_clash(d)) error_at(NT(n), "%s is a module, write %s::name", str_of(name), str_of(name)); break;
	}
	return set_type(n, TYPE_BAD);
}

/* a private field of a struct is visible only in the module that declares the struct
   (for a generic instance, the module of the generic declaration) */
static int field_visible(TypeId t, int idx, u32 tok) {
	TField *f = &tfields.v[types.v[t].fields + idx];
	u32 d = types.v[t].decl;
	if (!f->priv || d == NONE || decls.v[d].mod == cur_mod) return 1;
	error_at(tok, "%s is private to module %s", str_of(f->name), mod_shown(decls.v[d].mod));
	return 0;
}

static TypeId check_field(u32 n) {
	/* the base is not read as a whole: the field's own path decides what is checked */
	int sup = suppress_use;
	suppress_use = 1;
	TypeId bt = check_expr(NA(n), NONE);
	suppress_use = sup;
	if (TK(bt) == TY_PTR) use_place(NA(n));
	int ro = (node_cfl[NA(n)] & C_RO) != 0;
	if (TK(bt) == TY_PTR) {
		node_cfl[n] |= C_AUTODEREF;
		if (!types.v[bt].b) ro = 1;
		bt = types.v[bt].a;
	}
	StrId f = TOKSTR(NT(n));
	u32 off = 0;
	TypeId ft = NONE;
	/* the prelude's private fields; a Slice's are public */
	if (TK(bt) == TY_ARRAY || TK(bt) == TY_MAP || TK(bt) == TY_SLICE) type_seed_fields(bt);
	/* an instance met only behind a pointer so far has no offsets yet */
	if (UNLIKELY(!(types.v[bt].flags & TF_DONE))) type_layout(bt, NT(n));
	Type *b = &types.v[bt];
	if (b->kind == TY_STRUCT || b->kind == TY_STR || b->kind == TY_STRING || b->kind == TY_ARRAY || b->kind == TY_MAP || b->kind == TY_SLICE) {
		int idx = -1;
		ft = tfield_type(bt, f, &off, &idx);
		if (ft != NONE && b->kind != TY_STRUCT && b->kind != TY_SLICE && (f == S_len || f == S_cap || f == S_ptr)) {
			/* the prelude's private fields are the names of its functions */
			const char *x = arg_text(NA(n));
			error_at(NT(n), "%s is a function: write %s.%s() or %s(%s)", str_of(f), x, str_of(f), str_of(f), x);
			return set_type(n, TYPE_BAD);
		}
		if (ft != NONE && !field_visible(bt, idx, NT(n))) return set_type(n, TYPE_BAD);
	}
	if (b->kind == TY_BAD) return set_type(n, TYPE_BAD);
	if (ft == NONE) {
		if (b->kind == TY_ENUM && narrow_refused(NA(n), NT(n))) {}
		else if (b->kind == TY_ENUM) error_at(NT(n), "%s is an enum; match it with if x as %s.{ ... } first", type_str(bt), type_str(bt));
		else if (b->kind == TY_OPT) error_at(NT(n), "%s has no field %s: unwrap it first, if let v = x { v.%s }", type_str(bt), str_of(f), str_of(f));
		else error_at(NT(n), "%s has no field %s%s", type_str(bt), str_of(f), near_field(bt, f));
		return set_type(n, TYPE_BAD);
	}
	node_aux[n] = off;
	if (ro) { node_cfl[n] |= C_RO; ft = type_strip_mut(ft); }
	set_type(n, ft);
	if (!(node_cfl[n] & C_AUTODEREF)) use_place(n);
	return node_type[n];
}

/* ---- user-type indexing: x[i] is *op::index(&x, i), or *op::index_mut(&mut x, i) when written ---- */

/* set while a place is typed that is about to be written: by set, &mut, for mut.
   check_expr clears it on every node that is not a step along a place. */
static int write_ctx;

static u32 mk_node(int kind, int flags, int aux, u32 tok, u32 a, u32 b) {
	Node nd = {(u8)kind, (u8)flags, (u16)aux, tok, a, b};
	vpush(nodes, nd);
	sema_tables_grow();
	return nodes.n - 1;
}

/* a name token for a call the checker writes itself; it points at the source position of `like` */
static u32 synth_tok(u32 like, const char *name) {
	Tok t = toks.v[like];
	t.kind = T_IDENT; t.pad = 1;   /* not source: node_text skips it */
	vpush(toks, t);
	vpush(tok_val, intern_c(name));
	return toks.n - 1;
}

/* recv.name(args...) */
static u32 mk_hook_call(u32 like, enum HookKind k, u32 recv, const u32 *args, u32 nargs) {
	u32 rec = extra.n;
	vpush(extra, nargs);
	for (u32 i = 0; i < nargs; i++) vpush(extra, args[i]);
	u32 c = mk_node(N_DOTCALL, 0, k, synth_tok(like, hook_names[k]), recv, rec);
	node_cfl[c] |= C_USERIDX;   /* NX(c) selects the hook in lookup_for_call */
	return c;
}

/* the receiver for a write: &mut x for a value, mut p for a pointer */
static u32 mk_mut_recv(u32 tok, u32 base, TypeId bt) {
	u32 m = TK(bt) == TY_PTR ? mk_node(N_MARK, 0, MARK_MUT, tok, base, 0) : mk_node(N_ADDR, F_MUT, 0, tok, base, 0);
	node_cfl[m] |= C_USERIDX;
	return m;
}

static int is_user_type(TypeId t) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	return TK(t) == TY_STRUCT || TK(t) == TY_ENUM;
}

static TypeId check_expr(u32 n, TypeId exp);
static u32 lookup_fn_for_dot(StrId name, TypeId recv_t);


/* is the first parameter of d a *m T, a pointer as writable as the caller's mark? Then one op::index or op::each serves reads and writes */
static u32 placeholders(u32 d, TypeId *out);
static int first_param_follows_mark(u32 d) {
	if (d == NONE || !(decls.v[d].flags & DF_GENERIC)) return 0;
	u32 rec = NA(decls.v[d].node);
	if (!extra.v[rec + 1]) return 0;
	u32 p = extra.v[extra.v[rec]];
	TEnv save = tenv; u32 save_mod = cur_mod; TypeId ph[16];
	cur_mod = decls.v[d].mod;
	placeholders(d, ph); tenv_set(decl_tparams(d, NULL), ph);
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0; err_peeking++;
	TypeId pt = resolve_type(NA(p));
	err_peeking--; errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod;
	return TK(pt) == TY_PTR && types.v[pt].b >= 2;
}

/* rewrites the index node n into a deref of a call of op::index or op::index_mut, then checks it */
static TypeId index_by_call(u32 n, TypeId bt, int w) {
	u32 base = NA(n), idx = NB(n), tok = NT(n);
	int sup = suppress_use;
	TypeId ub = TK(bt) == TY_PTR ? types.v[bt].a : bt;
	enum HookKind fn = w ? H_INDEX_MUT : H_INDEX;
	/* a write with no op::index_mut: an op::index whose first parameter follows the mark takes &mut x too */
	if (w && std_impl(fn, bt) == NONE && first_param_follows_mark(std_impl(H_INDEX, bt))) fn = H_INDEX;
	if (std_impl(fn, bt) == NONE) {
		if (w && std_impl(H_INDEX, bt) != NONE)
			error_at(tok, "%s has op::index but no op::index_mut, so it cannot be written through [ ]: add #impl(op::index_mut), or implement #impl(op::index) on *m %s",
			type_str(ub), type_str(ub));
		else
			error_at(tok, "%s cannot be indexed: add #impl(op::%s) fn at[m](x: *m %s, key: Key) -> *m Elem", type_str(ub), hook_names[fn], type_str(ub));
		suppress_use = 0; check_value(idx, NONE, MV_BORROW); suppress_use = sup;
		return set_type(n, TYPE_BAD);
	}
	u32 recv = w ? mk_mut_recv(tok, base, bt) : base;
	u32 call = mk_hook_call(tok, fn, recv, &idx, 1);
	NK(n) = N_DEREF; NA(n) = call; NB(n) = 0;
	node_cfl[n] |= C_USERIDX;
	suppress_use = sup;
	return check_expr(n, NONE);
}

static TypeId check_index(u32 n) {
	int w = write_ctx;
	int sup = suppress_use;
	TypeId bt = check_expr(NA(n), NONE);
	write_ctx = 0;
	TypeId ub = TK(bt) == TY_PTR ? types.v[bt].a : bt;
	TypeId st = unchecked_slice_inner(ub);
	if (st != NONE) {
		if (w && types.v[st].b != 1) error_at(NT(n), "%s has read-only elements", type_str(ub));
		ub = st;
	} else if (is_user_type(bt)) return index_by_call(n, bt, w);
	suppress_use = 0;
	if (TK(ub) == TY_MAP) {
		/* m[k]: the key is checked like put's */
		TypeId kt = types.v[ub].a;
		check_value(NB(n), kt, MV_BORROW);
		suppress_use = sup;
	} else {
		TypeId it = check_value(NB(n), NONE, MV_BORROW);
		suppress_use = sup;
		if (!type_is_int(it) && TK(it) != TY_BAD) error_at(NT(NB(n)), "an index must be an integer, not %s", type_str(it));
		else coerce(NB(n), it, TYPE_INT, NT(NB(n)));
		if (type_is_int(it) && !widen_ok(it, TYPE_INT)) node_cfl[NB(n)] &= ~C_CONV; /* u64 indexes are fine */
	}
	if ((TK(ub) == TY_ARRAY || TK(ub) == TY_SLICE || TK(ub) == TY_FIXED) &&
		NK(NB(n)) == N_UN && NX(NB(n)) == T_MINUS && NK(NA(NB(n))) == N_INT && nums.v[NA(NA(NB(n)))] != 0)
		error_at(NT(NB(n)), "negative indexes do not count from the end: write xs[len(xs) - 1] for the last element");
	int ro = (node_cfl[NA(n)] & C_RO) != 0;
	if (TK(bt) == TY_PTR) { if (!types.v[bt].b) ro = 1; node_cfl[n] |= C_AUTODEREF; }
	bt = ub;
	if (TK(bt) == TY_SLICE && types.v[bt].b != 1) ro = 1;   /* Slice[T]: its ptr is a *T */
	TypeId et;
	switch (TK(bt)) {
	case TY_ARRAY: case TY_SLICE: et = types.v[bt].a; break;
	case TY_MAP: et = types.v[bt].b; break;
	case TY_FIXED:
		et = types.v[bt].a;
		/* a constant index is checked now */
		if (NK(NB(n)) == N_INT && nums.v[NA(NB(n))] >= types.v[bt].b)
			error_at(NT(NB(n)), "index %llu is out of range for %s", (unsigned long long)nums.v[NA(NB(n))], type_str(bt));
		break;
	case TY_STR: case TY_STRING:
		/* a Str is UTF-8, so a byte is asked for by name */
		error_at(NT(n), "a Str is not indexed: s.byte_at(i) for a byte, for c in s.chars() for the code points");
		et = TYPE_U8; break;
	case TY_BAD: return set_type(n, TYPE_BAD);
	default: error_at(NT(n), "%s cannot be indexed", type_str(bt)); return set_type(n, TYPE_BAD);
	}
	if (ro) { node_cfl[n] |= C_RO; et = type_strip_mut(et); }
	return set_type(n, et);
}

/* ---- argument marks, containers and allocators: the checks and their hints ---- */

static int cont_more;   /* the call being checked has arguments after the container: the hint shows ", ..." */
static u32 dot_recv = NONE;   /* the receiver of the dot-call being checked: a hint on it keeps the dot form */
/* the name a message shows for function d: a constructor, kept as Point.Point, reads Point */
static const char *fn_shown(u32 d) {
	StrId id = decls.v[d].name;
	const char *name = str_of(id);
	u32 len = str_len(id), half = len / 2;
	/* every call asks: the length and the middle byte settle nearly all names with no scan */
	if (!(len & 1) || name[half] != '.') return name;
	return !memchr(name, '.', half) && !memcmp(name, name + half + 1, half) ? name + half + 1 : name;
}

/* x.f: the receiver's text and the function called on it */
static COLD StrId call_subject(u32 receiver, const char *fname) {
	char text[400];
	int n = snprintf(text, sizeof text, "%s.%s", arg_text(receiver), fname);
	if (n < 0) n = 0;
	return intern(text, n < (int)sizeof text ? (u32)n : sizeof text - 1);
}
static StrId mark_subject;   /* mark_hint's: the receiver and call a quick fix names, x.f; NONE for an argument */
/* "write f(&mut x, ...)" or, for a dot-call's receiver, "write mut x.f(...)", which serves a value and a pointer; mark: "&mut" or "mut".
   Stages the edits for the error_code_at it goes into, and sets mark_subject. */
static COLD const char *mark_hint(u32 a, const char *fname, const char *mark, int more) {
	static char buf[400];
	mark_subject = NONE;
	u32 first = NONE, last = NONE;   /* the argument's source text, where the edits go */
	int placed = node_tokens(NK(a) == N_MARK || NK(a) == N_ADDR ? NA(a) : a, &first, &last);
	u32 at = placed ? toks.v[first].off : 0;
	if (a == dot_recv) {
		/* a call that a further call goes on from: the parentheses keep the mut on this one, (mut x.f()).g() */
		u32 lo = NONE, hi = NONE, close = NONE; int chained = 0;
		span_of(a, &lo, &hi);
		if (hi != NONE && hi + 3 < toks.n && toks.v[hi + 1].kind == T_DOT && toks.v[hi + 3].kind == T_LPAREN) {
			int depth = 0;
			for (u32 t = hi + 3; t < toks.n && toks.v[t].kind != T_EOF; t++) {
				int k = toks.v[t].kind;
				if (k == T_LPAREN || k == T_LBRACK) depth++;
				else if ((k == T_RPAREN || k == T_RBRACK) && --depth == 0) { chained = t + 1 < toks.n && toks.v[t + 1].kind == T_DOT; close = t; break; }
			}
		}
		/* the mark goes on the call that gives the receiver */
		if (NK(a) == N_DOTCALL) {
			snprintf(buf, sizeof buf, "write (mut %s).%s(%s)", arg_text(a), fname, more ? "..." : "");
			u32 open = last;   /* the receiver's own call: the subject is its text up to its arguments */
			for (int depth = 0; placed && open > first; open--) {
				if (tk_close(open)) depth++;
				else if (tk_open(open) && --depth == 0) break;
			}
			if (placed && tk_close(last) && toks.v[open].kind == T_LPAREN) {
				Module *m = &mods.v[toks.v[first].mod];
				mark_subject = intern(m->src + at, toks.v[open].off - at);
				diag_fix_stage(at, 0, "(mut ");
				diag_fix_stage(toks.v[last].off + tok_len(last), 0, ")");
			}
		} else if (chained) {
			snprintf(buf, sizeof buf, "write (mut %s.%s(%s))", arg_text(a), fname, more ? "..." : "");
			if (placed) {
				mark_subject = call_subject(a, fname);
				diag_fix_stage(at, 0, "(mut ");
				diag_fix_stage(toks.v[close].off + 1, 0, ")");
			}
		} else {
			snprintf(buf, sizeof buf, "write mut %s.%s(%s)", arg_text(a), fname, more ? "..." : "");
			if (placed) {
				mark_subject = call_subject(a, fname);
				diag_fix_stage(at, 0, "mut ");
			}
		}
	} else {
		snprintf(buf, sizeof buf, "write %s(%s %s%s)", fname, mark, arg_text(a), more ? ", ..." : "");
		if (placed) diag_fix_stage(at, 0, mark[0] == '&' ? "&mut " : "mut ");
	}
	return buf;
}
/* "f takes *mut T, write ...": the mark the argument a lacks, with the edits that write it; want is the parameter's type */
static COLD void mark_missing(u32 a, const char *fname, const char *want, const char *mark, int more) {
	const char *hint = mark_hint(a, fname, mark, more);
	error_code_at(NT(a), DCODE_MARK_MISSING, mark_subject, "%s takes %s, %s", fname, want, hint);
}
static COLD void mark_missing_ptr(u32 a, const char *fname, TypeId pointee, const char *mark, int more) {
	char want[256];
	snprintf(want, sizeof want, "*mut %s", type_str_bare(pointee));
	mark_missing(a, fname, want, mark, more);
}
/* mut x.f() on a value x: the receiver is &mut x. The node becomes that address; x is checked again under it */
static COLD void recv_mut_addr(u32 a) {
	/* The receiver has already been resolved. Only a global needs the call's #unsafe on its address. */
	int marked = (NF(a) & F_UNSAFEFN) && global_root(NA(a)) != NONE;
	nodes.v[a].kind = N_ADDR; nodes.v[a].flags = F_MUT | F_RECVMUT | (marked ? F_UNSAFEFN : 0); nodes.v[a].aux = 0;
}
/* was a written mut x.f(): its call's receiver carries the moved mark, so the *mut it gives may be passed on */
static COLD int chain_marked(u32 a) {
	u32 x = a;
	while (NK(x) == N_FIELDX || NK(x) == N_INDEX) x = NA(x);
	if (NK(x) != N_DOTCALL) return 0;
	u32 r = NA(x);
	return (NK(r) == N_MARK || NK(r) == N_ADDR) && (NF(r) & F_RECVMUT);
}
/* a mut mark where the function only reads */
static COLD void mut_unneeded(u32 a, const char *fname) {
	if (NF(a) & F_RECVMUT) error_code_at(NT(a), DCODE_DROP_MUT, NONE, "%s only reads %s: drop the mut", fname, arg_text(NA(a)));
	else error_at(NT(a), "nothing to mutate");
}

static int allocator_missing;   /* check_ptr_arg found a value where the allocator goes */
/* std/mem's Allocator, or NONE when the program does not load it. Every call that takes an allocator asks,
   so the declaration is found once for a program and kept: check_reset clears it */
static u32 allocator_decl = NONE;
static TypeId allocator_type(void) {
	if (allocator_decl != NONE) return decls.v[allocator_decl].type;
	for (u32 d = 0; d < decls.n; d++)
		if (decls.v[d].kind == D_TYPE && std_kind(decls.v[d].mod) == SK_MEM && !strcmp(str_of(decls.v[d].name), "Allocator")) {
			allocator_decl = d;
			return decls.v[d].type;
		}
	return NONE;
}

/* a builtin container argument; want_mut: needs &mut c or mut p. Returns the container type. */
static TypeId check_container_arg(u32 a, int want_mut, const char *fname) {
	int more = cont_more;   /* before the argument is checked: a call inside it sets its own */
	if (want_mut) {
		if (NK(a) == N_ADDR && (NF(a) & F_MUT)) { TypeId t = check_expr(a, NONE); return TK(t) == TY_PTR ? types.v[t].a : TYPE_BAD; }
		if (NK(a) == N_MARK && NX(a) == MARK_MUT) {
			if (NF(a) & F_RECVMUT) write_ctx = 1;   /* mut g[i].f(): a user type's g[i] is op::index_mut */
			TypeId t = check_expr(NA(a), NONE);
			set_type(a, t);
			if (TK(t) != TY_PTR && (NF(a) & F_RECVMUT)) { recv_mut_addr(a); return check_container_arg(a, want_mut, fname); }
			if ((NF(a) & F_RECVMUT) && TK(t) == TY_PTR && !types.v[t].b) {
				error_at(NT(a), "%s is %s, read-only: take *mut to write through it", arg_text(NA(a)), type_str(t));
				return TYPE_BAD;
			}
			/* mut xs of a writable view handed on: &mut xs */
			if (TK(t) == TY_SLICE && types.v[t].b == 1 && is_place(NA(a))) {
				recv_mut_addr(a); nodes.v[a].flags &= ~F_RECVMUT; return check_container_arg(a, want_mut, fname);
			}
			if (TK(t) != TY_PTR || !types.v[t].b) {
				if (TK(t) != TY_BAD) error_at(NT(a), "%s is not a *mut pointer, write &mut %s", type_str(t), arg_text(a));
				return TYPE_BAD;
			}
			if (loops.n && a != lends_elements) check_source_change(NA(a), CHANGE_LEND, NT(a));
			return types.v[t].a;
		}
		TypeId t = check_expr(a, NONE);
		if (TK(t) == TY_PTR && types.v[t].b && chain_marked(a)) return types.v[t].a;   /* mut g.row_mut(1).push(5) */
		if (TK(t) != TY_BAD && chain_marked(a))
			error_at(NT(a), "%s writes what this call gives, a temporary: bind it, let mut v = ..., then mut v.%s(...)", fname, fname);
		else if (TK(t) == TY_PTR) mark_missing_ptr(a, fname, types.v[t].a, "mut", more);
		else if (TK(t) != TY_BAD && !is_place(a))
			error_at(NT(a), "%s changes its first argument, and %s is not a place", fname, arg_text(a)), t = TYPE_BAD;
		else if (TK(t) != TY_BAD) mark_missing_ptr(a, fname, t, "&mut", more);
		return TK(t) == TY_PTR ? types.v[t].a : t;
	}
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) {
		mut_unneeded(a, fname); TypeId t = check_expr(NA(a), NONE); set_type(a, t);
		return TK(t) == TY_PTR ? types.v[t].a : t;
	}
	if (NK(a) == N_ADDR && (NF(a) & F_MUT)) {   /* the place without the &mut, which would fail again on a let */
		error_at(NT(a), "nothing to mutate: a value is passed, write %s", arg_text(a));
		TypeId t = check_expr(NA(a), NONE); set_type(a, TYPE_BAD); return t;
	}
	TypeId t = check_expr(a, NONE);
	if (TK(t) == TY_PTR) return types.v[t].a;
	node_cfl[a] |= C_ADDR;
	if (!is_place(a)) {
		node_cfl[a] |= C_TEMP;
		if (type_is_own(t) && NK(a) != N_MARK) error_at(NT(a), "result not consumed");
	}
	return t;
}
