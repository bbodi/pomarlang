/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Statements
 * ====================================================================== */

static void check_stmt_after(u32 n, u32 prev);

/* ---- blocks ---- */
static TypeId check_block(u32 n) {
	if (NK(n) != N_BLOCK) { check_branch(n, NONE, 0); return reach ? TYPE_NOTHING : TYPE_NEVER; }
	scope_push();
	for (u32 i = 0; i < NB(n); i++) {
		u32 st = extra.v[NA(n) + i];
		if (NK(st) == N_IF) lint_guard_run(n, i);
		check_stmt_after(st, i ? extra.v[NA(n) + i - 1] : NONE);
	}
	lint_mut_scope(n);
	scope_pop(NT(n));
	return set_type(n, reach ? TYPE_NOTHING : TYPE_NEVER);
}

/* return a orelse return b: the fallback is the returned value already */
static void return_twice(u32 value) {
	if (NK(value) != N_ORELSE || extra.v[NB(value)] != ORELSE_EXPR) return;
	u32 rhs = extra.v[NB(value) + 2];
	if (NK(rhs) != N_RETURN || NA(rhs) == NONE) return;
	int kind = TK(fret);
	/* a ?T or a T | E the orelse was not lifted to: there the plain fallback would not have the returned type */
	if (kind == TY_OPT || kind == TY_BAD || (kind == TY_RESULT && node_type[value] != fret)) return;
	error_at(NT(rhs), "return ... orelse return says return twice: write return %s orelse %s", node_str(NA(value), 0, "a"), node_str(NA(rhs), 1, "b"));
}

static TypeId check_block_value(u32 n, TypeId exp) {
	if (NK(n) != N_BLOCK) return check_value(n, exp, MV_MOVE);
	scope_push();
	u32 cnt = NB(n);
	TypeId t = TYPE_NOTHING;
	for (u32 i = 0; i + 1 < cnt; i++) {
		u32 st = extra.v[NA(n) + i];
		if (NK(st) == N_IF) lint_guard_run(n, i);
		check_stmt_after(st, i ? extra.v[NA(n) + i - 1] : NONE);
	}
	if (cnt) {
		u32 last = extra.v[NA(n) + cnt - 1];
		if (tail_is_value(last)) { last = mk_node(N_EXPRSTMT, 0, 0, NT(last), last, 0); extra.v[NA(n) + cnt - 1] = last; }
		if (NK(last) == N_EXPRSTMT) { t = check_value(NA(last), exp, MV_MOVE); node_type[last] = t; node_aux[n] = 1; }
		else {
			check_stmt_after(last, cnt > 1 ? extra.v[NA(n) + cnt - 2] : NONE);
			if (reach) {
			if (exp != NONE && exp != TYPE_NOTHING) error_at(NT(last), "the block must end in a value of type %s, or leave", type_str(exp));
			t = TYPE_NOTHING;
		}
			else t = TYPE_NEVER;
		}
	} else if (exp != NONE && exp != TYPE_NOTHING) error_at(NT(n), "the block must end in a value of type %s, or leave", type_str(exp));
	if (!reach) t = TYPE_NEVER;
	lint_mut_scope(n);
	scope_pop(NT(n));
	return set_type(n, t);
}

/* ---- let and set ---- */
static void check_let(u32 n) {
	TypeId dt = NB(n) != NONE ? resolve_type(NB(n)) : NONE;
	int discard = (NF(n) & F_DISCARD) != 0;
	TypeId t = check_value(NA(n), dt, discard ? MV_DISCARD : MV_MOVE);
	if (dt == NONE) {
		dt = decay(t);
		if (dt != t) coerce(NA(n), t, dt, NT(n));
		if (TK(t) == TY_NONE_LIT) { error_at(NT(n), "cannot infer the type of none, write let x: ?T = none"); dt = TYPE_BAD; }
		if (TK(t) == TY_NOTHING && !discard) { error_at(NT(n), "%s has no value", "this expression"); dt = TYPE_BAD; }
		if (TK(t) == TY_NEVER) dt = TYPE_BAD;
	}
	if (discard) {
		if (type_is_own(dt)) error_at(NT(n), "cannot discard an own value of type %s: bind it with let own and consume it", type_str(dt));
		node_type[n] = TYPE_NOTHING;
		return;
	}
	int mut = (NF(n) & F_MUT) != 0, own = (NF(n) & F_OWN) != 0;
	/* an own binding says so at the name, and is writable like an own parameter */
	if (TK(dt) != TY_BAD && TK(dt) != TY_NEVER) {
		const char *nm = str_of(TOKSTR(NT(n)));
		if (type_is_own(dt) && !own) error_code_at(NT(n), DCODE_LET_OWN, NONE, "%s is own, write let own %s", type_str_bare(dt), nm);
		else if (own && !type_is_own(dt) && inst_ctx == NONE) error_at(NT(n), "%s is plain: write let %s or let mut %s", type_str(dt), nm, nm);
	}
	if (own) mut = 1;
	if (mut && (node_cfl[NA(n)] & C_STATIC_LITERAL) && TK(dt) == TY_ARRAY)
		error_at(NT(n), "a constant list is read-only: clone(mut allocator, [...]) before changing it");
	if (mut) check_launder(NA(n), t, NT(NA(n)));
	node_ref[n] = declare_local(D_LOCAL, TOKSTR(NT(n)), dt, NT(n), mut ? DF_MUT : DF_RO);
	if (node_cfl[NA(n)] & C_STATIC_LITERAL) decls.v[node_ref[n]].flags |= DF_CONSTBUF;
	/* an immutable binding of an outer value (a copy, a constructor of copies) stays outer */
	if (NA(n) != NONE && type_has_ptr(dt) && stack_addr(NA(n))) { decls.v[node_ref[n]].flags |= DF_STACKPTR; keep_roots(NA(n), NT(n)); }
	node_type[n] = dt;
}

/* the slice a written place indexes, when its elements are read-only: s[i] or s[i].f with s a Slice[T] or a *Slice[T] */
static TypeId ro_slice_elem(u32 place) {
	u32 p = place;
	while (NK(p) == N_FIELDX) p = NA(p);
	if (NK(p) != N_INDEX) return NONE;
	TypeId bt = node_type[NA(p)];
	if (TK(bt) == TY_PTR) bt = types.v[bt].a;
	return TK(bt) == TY_SLICE && types.v[bt].b != 1 ? bt : NONE;
}

/* the local of this name when nothing has read it yet */
static NOINLINE u32 unread_local(StrId name) {
	u32 d = lookup_local(name);
	return d != NONE && !(decls.v[d].flags & DF_READ) ? d : NONE;
}

static void check_set(u32 n) {
	u32 place = NA(n), val = NB(n);
	int op = NX(n);
	suppress_use = 1;
	write_ctx = 1;
	int marked = (NF(n) & F_UNSAFEFN) != 0;
	global_ok = marked;
	u32 target = op == T_EQ && NK(place) == N_IDENT ? unread_local(NA(place)) : NONE;
	TypeId pt = check_expr(place, NONE);
	/* set x = v writes x, it does not read it */
	if (target != NONE && node_ref[place] == target) decls.v[target].flags = (decls.v[target].flags & ~DF_READ) | DF_WRITTEN;
	global_ok = 0;
	write_ctx = 0;
	suppress_use = 0;
	if (!is_place(place)) { error_at(NT(place), "cannot assign to this"); check_expr(val, NONE); return; }
	u32 g = global_root(place);
	if (marked && g == NONE) error_at(NT(n), "#unsafe set marks a write to a global let mut");
	if (!marked && g != NONE) error_at(NT(n), "%s is a global, write #unsafe set", str_of(decls.v[g].name));
	else if (!writable(place) && ro_slice_elem(place) != NONE) {
		TypeId slice_type = ro_slice_elem(place);
		u32 ip = place; while (NK(ip) == N_FIELDX) ip = NA(ip);
		error_at(NT(place), "%s is a %s: its elements are read-only; a writable view is Slice[%s, mut], []mut %s or mut a.slice(i, j)",
			arg_text(NA(ip)), type_str(node_type[NA(ip)]), type_str(types.v[slice_type].a), type_str(types.v[slice_type].a));
	}
	else if (!writable(place)) {
		u32 root = place_root(place);
		if (root != NONE && root < decls.n) {
			u32 d = root;
			StrId nm = decls.v[d].name;
			if (decls.v[d].flags & DF_LOOPCOPY) {
				loop_copy_error(NT(place), place, "this set");
			}
			else if (slice_param_hint(d) && NK(place) == N_INDEX)
				error_at(NT(place), "%s is read-only: declare it %s to write its elements", str_of(nm), slice_param_hint(d));
			else if (decls.v[d].kind == D_PARAM)
				error_at(NT(place), "%s is a parameter; parameters are read-only: copy it into a let mut, or take %s to write the caller's",
					str_of(nm), param_mut_hint(d));
			else if (decls.v[d].kind == D_STATIC) error_at(NT(place), "%s is a global let, it does not change", str_of(nm));
			else error_code_at(NT(place), DCODE_NOT_LET_MUT, nm, "%s is not let mut: declare it let mut", str_of(nm));
		} else if (0) {
			u32 d = node_ref[place];
			if (decls.v[d].kind == D_PARAM) error_at(NT(place), "%s is a parameter; parameters are read-only", str_of(NA(place)));
			else if (decls.v[d].kind == D_STATIC) error_at(NT(place), "%s is a global let, it does not change", str_of(NA(place)));
			else error_at(NT(place), "%s is not let mut", str_of(NA(place)));
		} else if (node_cfl[place] & C_RO) {
			/* name the binding the pointer was read from, and the mark it needs */
			u32 b = place;
			while (NK(b) == N_FIELDX || NK(b) == N_INDEX || NK(b) == N_DEREF) b = NA(b);
			u32 bd = NK(b) == N_IDENT ? node_ref[b] : NONE;
			/* the binding is mut: the pointer is not */
			if (bd != NONE && decls.v[bd].kind == D_LOCAL && (decls.v[bd].flags & DF_MUT) && TK(decls.v[bd].type) == TY_PTR)
				error_at(NT(place), "read-only: %s is a %s, which cannot be written through; take a *mut", str_of(NA(b)), type_str(decls.v[bd].type));
			else if (bd != NONE && decls.v[bd].kind == D_LOCAL)
				error_at(NT(place), "read-only: %s needs mut to write through it (let mut, for mut, if let mut, { mut x => })", str_of(NA(b)));
			else error_at(NT(place), "read-only, reached through a read-only value");
		}
		else error_at(NT(place), "read-only place");
	}
	if (op != T_EQ) {
		TypeId vt = check_value(val, type_is_num(pt) ? pt : NONE, MV_BORROW);
		if (!type_is_num(pt) && TK(pt) != TY_BAD) {
			if (op == T_PLUSEQ && TK(pt) == TY_STRING)
				error_at(NT(n), "a String has no +=: write mut %s.push_str(mut allocator, %s)", arg_text(place), arg_text(val));
			else if (TK(pt) == TY_PTR && types.v[pt].b && type_is_num(types.v[pt].a))
				error_at(NT(n), "%s is a %s: write set *%s %s %s", arg_text(place), type_str(pt), arg_text(place), tok_name(op), arg_text(val));
			else error_at(NT(n), "%s needs a number", tok_name(op));
		}
		else if (type_is_num(vt) && !widen_ok(vt, pt) && vt != pt) {}
		use_place(place);
		return;
	}
	int e0 = n_errors;
	TypeId vt = check_value(val, pt, MV_MOVE);
	if (n_errors == e0) check_launder(val, vt, NT(val));
	check_stack_escape(val, pt, place, NT(val));
	if (type_is_own(pt) && reach) {
		int ex; u32 p = place_path(place, &ex);
		TypeId mt = NK(place) == N_INDEX ? node_type[NA(place)] : NONE;
		if (mt != NONE && TK(mt) == TY_PTR) mt = types.v[mt].a;
		if (p != NONE && ex) path_assign(p, NT(n));
		else if (mt != NONE && TK(mt) == TY_MAP) {}   /* set m[k] = own v: a new entry; the key there already is a panic, no value is lost */
		else error_at(NT(n), "cannot overwrite an own value through a pointer or an index, use replace");
	}
}

/* ---- jumps and loops ---- */
static void check_jump(u32 n, int is_break) {
	StrId label = NB(n);
	int target = -1, crossed_own = 0;
	for (u32 i = loops.n; i-- > 0;) {
		LoopCtx *l = &loops.v[i];
		if (label != NONE) {
			if (l->kind == LK_LOOP && l->label == label) { target = (int)i; break; }
			if (l->kind == LK_BLOCK && l->own_block) crossed_own = 1;
			continue;
		}
		target = (int)i; break;
	}
	if (target < 0) {
		if (label != NONE) error_at(NT(n), "no loop labelled %s", str_of(label));
		else error_at(NT(n), "nothing to %s", is_break ? "break" : "continue");
		reach = 0;
		return;
	}
	LoopCtx *l = &loops.v[target];
	if (l->kind == LK_BLOCK && is_break) {
		if (l->block_nobreak) error_at(NT(n), "cannot break out of %s: %s", str_of(l->block_fn), l->block_nobreak);
		if (l->own_block) error_at(NT(n), "break would leave the remaining own values unconsumed");
	}
	if (crossed_own) error_at(NT(n), "break would leave the remaining own values unconsumed");
	check_consumed_from(l->locals_mark, NT(n), is_break ? "before break" : "before continue");
	if (reach) {
		if (!is_break || l->is_while || l->kind == LK_BLOCK) loop_state_check(l, NT(n), is_break ? "break: the loop" : "continue: the loop");
		else if (!l->has_brk) { l->brk = snap_take(); l->has_brk = 1; }
		else for (u32 p = 0; p < l->brk.n; p++) if (snap_bit(&l->brk, p) != bit(p)) {
			error_at(NT(n), "%s consumed at one break but not at another", path_name(p)); break;
		}
	}
	reach = 0;
}

static void push_loop(int kind, StrId label, int is_while) {
	LoopCtx lc = {0};
	lc.kind = kind; lc.label = label; lc.locals_mark = locals.n; lc.entry = snap_take(); lc.is_while = is_while;
	lc.block_ret = TYPE_NOTHING;
	vpush(loops, lc);
}
static void pop_loop(u32 tok, int is_while) {
	LoopCtx *l = &loops.v[loops.n - 1];
	if (reach) loop_state_check(l, tok, "the loop");
	if (is_while) { snap_restore(l->entry); reach = 1; }
	else if (l->has_brk) { snap_restore(l->brk); reach = 1; }
	else reach = 0;
	if (l->has_brk) snap_free(&l->brk);
	snap_free(&l->entry);
	loops.n--;
}

/* ---- the body of a #block argument ---- */
static void check_block_body(u32 *ptoks_in, u32 np, u32 body, TypeId bt, int kind_block, int own_block, StrId fn, const char *nobreak, u32 tok, u32 rec_out) {
	/* ptoks_in may point into extra, which grows below */
	u32 ptoks[16];
	for (u32 i = 0; i < np && i < 16; i++) ptoks[i] = ptoks_in[i];
	push_loop(kind_block ? LK_BLOCK : LK_LOOP, NONE, 1);
	LoopCtx *l = &loops.v[loops.n - 1];
	l->own_block = own_block; l->block_fn = fn; l->block_nobreak = nobreak;
	TypeId ret = types.v[bt].b;
	l->block_ret = ret;
	scope_push();
	for (u32 i = 0; i < np && i < types.v[bt].count; i++) {
		TField f = tfields.v[types.v[bt].fields + i];
		int own = f.offset && type_is_own(f.type);
		/* like let: read-only unless written `mut name` or handed over as own */
		u32 tk = ptoks[i] & ~MUT_BIT;
		int fl = (own || (ptoks[i] & MUT_BIT)) ? DF_MUT : DF_RO;
		u32 d = declare_local(D_LOCAL, TOKSTR(tk), f.type, tk, fl);
		if (rec_out != NONE) extra.v[rec_out + i] = d;
	}
	if (ret != TYPE_NOTHING && ret != NONE) check_block_value(body, ret);
	else check_block(body);
	scope_pop(tok);
	pop_loop(tok, 1);
}

enum { FK_RANGE, FK_ARRAY, FK_ARRAY_PTR, FK_MAP, FK_MAP_PTR, FK_STR, FK_FREE, FK_DRAIN, FK_INLINE, FK_SPLIT };
enum { FK_CHAN = 105 };   /* for over a Channel: every message until it is closed and empty */
/* for k, v in consume(own m): the map consumed, each own value handed over;
   free(own m, mut a): the same, then the tables go back */
enum { FK_MAP_FREE = 106, FK_MAP_RELEASE };
enum { FK_CHAN_FREE = 108 };   /* for message in consume(own channel): the same, and the channel is consumed */
enum { FK_ARRAY_RELEASE = 109 };   /* for x in free(own a, mut allocator): as consume, then the buffer goes back */
enum { FK_FIXED = 100, FK_FIXED_PTR };   /* for over a [N]T */

/* ---- prelude functions: called by bare name, picked by the first argument's type ---- */

/* a plain pub function of the prelude (is_digit, join, split_each), callable by its bare name; builtins are found before this */
static u32 prelude_fn(StrId name) {
	u32 pre[] = {prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod};
	for (u32 i = 0; i < 5; i++) {
		if (pre[i] >= mods.n) continue;
		u32 d = module_lookup(pre[i], name);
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
/* a prelude function a bare call reaches: as_bytes, ptr and slice are builtins only a dot-call reaches */
static int prelude_bare_fn(u32 p, StrId name) {
	if (p == NONE || decls.v[p].kind != D_FN || !(decls.v[p].flags & DF_PUB)) return 0;
	if (!(decls.v[p].flags & DF_BUILTIN)) return 1;
	return bi_has_sig(decls.v[p].aux2) || (bi_ids[decls.v[p].aux2] == name && decls.v[p].aux2 != BI_SLICE);   /* map::free carries its signature */
}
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
/* the prelude's min[T], clamp[T], Hex.from[T] and the like count as taking numbers, so a module's own max for its
   own type stays this module's; clone, some, ok and forget take anything */
static StrId prelude_first_kind(u32 p) {
	StrId k = fn_first_kind(p);
	int bi = (decls.v[p].flags & DF_BUILTIN) ? decls.v[p].aux2 : BI_NONE;
	return k == FIRST_ANY && bi != BI_CLONE && bi != BI_FORGET && bi != BI_SOME ? FIRST_NUM : k;
}
static int first_kind_accepts(StrId k, TypeId t) {
	int tk = TK(t);
	if (k == FIRST_SEQ) return tk == TY_ARRAY || tk == TY_FIXED || tk == TY_SLICE;
	if (k == FIRST_TEXT) return tk == TY_STR || tk == TY_STRING;
	if (k == FIRST_NUM) return type_is_num(t);
	return k == FIRST_ANY || (k != FIRST_NONE && (types.v[t].name == k || type_nominal(t) == k));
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
	u32 pre[] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod};
	int any = 0;
	for (u32 i = 0; i < 5; i++) if (pre[i] < mods.n && prelude_bare_fn(module_lookup(pre[i], name), name)) any = 1;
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
	for (u32 i = 0; i < 5 && p == NONE; i++) {
		if (pre[i] >= mods.n) continue;
		u32 e = module_lookup(pre[i], name);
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
	u32 pre[] = {prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod};
	u32 dm = toks.v[decls.v[d].tok].mod;
	for (u32 i = 0; i < 5; i++) {
		if (pre[i] >= mods.n || pre[i] == dm) continue;
		u32 e = module_lookup(pre[i], name);
		if (e != NONE && e != d && decls.v[e].kind == D_FN && (decls.v[e].flags & DF_PUB) &&
				(!(decls.v[e].flags & DF_BUILTIN) || bi_has_sig(decls.v[e].aux2)))
			return prelude_by_arg_slow(first_arg, name, d);
	}
	return d;
}

/* ---- for ---- */

/* is the for's iterator a builtin iteration or a call of an inline function? */
static int iter_is_special(u32 call, StrId *name, int *is_dot) {
	*is_dot = NK(call) == N_DOTCALL;
	u32 d = NONE;
	if (NK(call) == N_CALL && NK(NA(call)) == N_IDENT) {
		StrId nm = NA(NA(call));
		*name = nm;
		if (lookup_local(nm) != NONE) return 0;
		u32 md = module_lookup(cur_mod, nm);
		if (md == NONE && parsed_use) md = use_lookup(cur_mod, nm, NONE);
		if (md == NONE) md = prelude_fn(nm);
		if (md == NONE) return 1; /* a builtin name, checked later */
		d = md;
		if (!(decls.v[d].flags & DF_BUILTIN) && is_prelude_mod(decls.v[d].mod) && extra.v[NB(call)] > 0) {
			/* a prelude name more than one module declares, free(own m, ...): the first argument's type picks, as the dot form does */
			u32 a0 = extra.v[NB(call) + 1];
			while (NK(a0) == N_MARK || NK(a0) == N_ADDR) a0 = NA(a0);
			u32 fd = lookup_fn_for_dot(nm, recv_type_peek(a0));
			if (fd != NONE) d = fd;
		}
	} else if (NK(call) == N_CALL && NK(NA(call)) == N_QUAL) {
		u32 m = lookup_import(cur_mod, NA(NA(call)), NT(NA(call)));
		if (m == NONE) return 0;
		u32 md = module_lookup(m, NB(NA(call)));
		*name = NB(NA(call));
		if (md == NONE) return 0;
		d = md;
	} else if (NK(call) == N_DOTCALL) {
		*name = TOKSTR(NT(call));
		TypeId rt = recv_type_peek(NA(call));
		d = lookup_for_call(call, *name, rt);
		if (d == NONE) return 1;
	} else return 0;
	if (decls.v[d].flags & DF_BUILTIN) {
		/* a for-loop source the compiler runs: free, split, each. Any other builtin's result is a value to loop over, as a.slice(i, j) or s.as_bytes() */
		u32 b = decls.v[d].aux2;
		return b == BI_EACH || b == BI_EACH_INDEXED || b == BI_SPLIT || b == BI_CONSUME || b == BI_DRAIN || b == BI_CHAN_EACH || b == BI_FREE;
	}
	return decls.v[d].kind == D_FN && (decls.v[d].flags & DF_INLINE);
}

/* the for names nv variables and the block of inline function d takes another number */
static COLD void for_count_error(u32 n, u32 d, TypeId bt, u32 nv) {
	Sig *s = &sigs.v[decls.v[d].aux];
	const char *fname = str_of(decls.v[d].name);
	/* for i, x in xs.iter(): an array's short form, which an iterator says by name */
	if (nv == 2 && types.v[bt].count == 1 && s->np && is_iter_type(sparams.v[s->pstart].type) && decls.v[d].hook == std_hooks[H_EACH])
		error_at(NT(n), "an iterator yields one value: for the count too, end the chain with .each_indexed()");
	else error_at(NT(n), "the block of %s takes %u variables", fname, types.v[bt].count);
}

/* `for mut x in a`: x is the loop's own copy of an element, there to write through a *mut it holds. A copy that
   holds none writes nothing, and one read through a read-only container has lost its mut. The copy itself stays as
   it is, like a pointer parameter: DF_LOOPCOPY makes it no writable place, so a set of it is an error and not lost.
   A Channel is exempt from the read-only check: a message is received, not read in place.
   Returns 0 after an error, and the variable is then bound as a plain mut, so the loop gets one error */
static NOINLINE int for_copy_check(u32 iter, TypeId c, TypeId vt, int kind) {
	TypeId it = node_type[iter];
	int isptr = TK(it) == TY_PTR;
	if (TK(vt) == TY_BAD) return 0;
	type_layout(vt, NT(iter));
	if (!(types.v[vt].flags & TF_HAS_MUT)) {
		error_at(NT(iter), "for mut needs %s: a copy of %s holds no *mut to write through", isptr ? "mut a" : "&mut a", type_str(vt));
		return 0;
	}
	if (kind == FK_CHAN) return 1;   /* a message is received, not read in place */
	if ((node_cfl[iter] & C_RO) || (isptr && !types.v[it].b) || (TK(c) == TY_SLICE && types.v[c].b != 1)) {
		error_at(NT(iter), "%s is read-only here, and so is what its elements point at: for mut has nothing to write through", arg_text(iter));
		return 0;
	}
	return 1;
}

/* `for x in v` over a user type calls its op::each function, `for mut x in v` its op::each_mut:
   the iterator becomes the dot-call v.op::each() and the loop goes on as one over an inline function */
static u32 overload_iter(u32 iter, u32 iter_slot, int want_mut) {
	u32 inner = iter;
	int mark = 0;   /* 1 mut x, 2 &mut x, 3 &x */
	if (NK(inner) == N_MARK && NX(inner) == MARK_MUT) { inner = NA(inner); mark = 1; }
	else if (NK(inner) == N_ADDR) { inner = NA(inner); mark = (NF(iter) & F_MUT) ? 2 : 3; }
	TypeId bt = recv_type_peek_w(inner, want_mut);
	if (!is_user_type(bt)) return iter;
	TypeId ub = TK(bt) == TY_PTR ? types.v[bt].a : bt;
	enum HookKind fn = want_mut ? H_EACH_MUT : H_EACH;
	/* for mut with no op::each_mut: an op::each whose first parameter follows the mark takes &mut x too */
	if (want_mut && std_impl(fn, bt) == NONE && first_param_follows_mark(std_impl(H_EACH, bt))) fn = H_EACH;
	if (std_impl(fn, bt) == NONE) {
		error_at(NT(iter), "cannot iterate over %s: add #impl(op::%s)", type_str(ub), hook_names[fn]);
		return NONE;
	}
	int isptr = TK(bt) == TY_PTR;
	if (want_mut) {
		if (mark == 3) error_at(NT(iter), "&a is read-only: write &mut a");
		else if (mark == 0) error_at(NT(iter), isptr ? "for mut needs mut a" : "for mut needs &mut a");
		else if (mark == 1 && !isptr) error_at(NT(iter), "mut a needs a *mut pointer: write &mut a");
		else if (mark == 2 && isptr) error_at(NT(iter), "a is a pointer: write for mut p in mut a");
	} else if (mark == 1 || mark == 2) error_at(NT(iter), "write for mut p in &mut a");
	u32 call = mk_hook_call(NT(iter), fn, want_mut ? mk_mut_recv(NT(iter), inner, bt) : iter, NULL, 0);
	extra.v[iter_slot] = call;
	return call;
}

/* ---- for i in 0..xs.len() that uses i only as xs[i]: an element loop says so ---- */

typedef struct { u32 xs, ivar; int bad, wrote, whole, hits, mut_copy; } IdxLint;   /* whole: set xs[i] = v, not just a field of it; mut_copy: let mut x = xs[i] */
enum { IL_READ, IL_WRITE, IL_MOVE };
/* p is xs, or a path xs goes through: a, a.model for a.model.cells */
static int il_prefix(u32 p, u32 xs) {
	for (;; xs = NA(xs)) {
		if (same_place(p, xs)) return 1;
		if (NK(xs) != N_FIELDX) return 0;
	}
}
static void il_walk(IdxLint *L, u32 n, int ctx);
static void il_list(IdxLint *L, u32 first, u32 count) { for (u32 i = 0; i < count && !L->bad; i++) il_walk(L, extra.v[first + i], IL_READ); }
static void il_walk(IdxLint *L, u32 n, int ctx) {
	if (n == NONE || L->bad) return;
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_IDENT:
		/* i beside xs[i], as in ys[i] or i + 1: the index is needed. Or the whole of a, handed on */
		if (node_ref[n] == L->ivar || il_prefix(n, L->xs)) L->bad = 1;
		return;
	case N_FIELDX:
		if (il_prefix(n, L->xs)) { L->bad = 1; return; }   /* xs itself, or a.model: a push, a len, a mut lend */
		if (il_prefix(a, L->xs)) return;                 /* a.logins beside a.model.cells */
		il_walk(L, a, ctx); return;
	case N_INDEX:
		if (same_place(a, L->xs)) {
			if (NK(b) != N_IDENT || node_ref[b] != L->ivar || ctx == IL_MOVE) { L->bad = 1; return; }
			if (ctx == IL_WRITE) L->wrote = 1;
			L->hits++;
			return;
		}
		il_walk(L, a, ctx); il_walk(L, b, IL_READ); return;
	case N_SET:
		if (NK(a) == N_INDEX && same_place(NA(a), L->xs)) L->whole = 1;
		il_walk(L, a, IL_WRITE); il_walk(L, b, IL_READ); return;
	case N_ADDR: il_walk(L, a, (NF(n) & F_MUT) ? IL_WRITE : IL_READ); return;
	case N_MARK: il_walk(L, a, (NX(n) & MARK_OWN) ? IL_MOVE : IL_WRITE); return;
	case N_DOTCALL: il_walk(L, a, ctx); il_list(L, b + 1, extra.v[b]); return;   /* mut x.f() puts its mark around the call */
	case N_CALL: il_walk(L, a, IL_READ); il_list(L, b + 1, extra.v[b]); return;
	case N_BIN: il_walk(L, a, IL_READ); il_walk(L, b, IL_READ); return;
	case N_LET:
		if ((NF(n) & F_MUT) && NK(a) == N_INDEX && same_place(NA(a), L->xs)) L->mut_copy = 1;
		il_walk(L, a, IL_READ); return;
	case N_DEREF: case N_UN: case N_NAMED: case N_UNSAFE: case N_ALLOC: case N_RETURN: case N_EXPRSTMT:
		il_walk(L, a, IL_READ); return;
	case N_CAST: case N_IS: il_walk(L, b, IL_READ); return;
	case N_BLOCK: case N_ARRAYLIT: case N_ANONLIT: il_list(L, a, b); return;
	case N_FIXEDLIT: il_list(L, b + 2, extra.v[b + 1]); return;
	case N_IF: il_walk(L, a, IL_READ); il_walk(L, extra.v[b], IL_READ); il_walk(L, extra.v[b + 1], IL_READ); return;
	case N_IFLET:
		il_walk(L, extra.v[a], IL_READ); il_walk(L, extra.v[a + 1], IL_READ); il_walk(L, extra.v[a + 2], IL_READ); il_walk(L, extra.v[a + 4], IL_READ);
		return;
	case N_IFAS: il_walk(L, AS_LET(n), IL_READ); il_walk(L, a, IL_READ); il_walk(L, extra.v[b + 1], IL_READ); il_walk(L, extra.v[b + 2], IL_READ); il_walk(L, extra.v[b + 3], IL_READ); return;
	case N_MATCH: il_walk(L, AS_LET(n), IL_READ); il_walk(L, a, IL_READ); for (u32 i = 0; i < extra.v[b + 1]; i++) il_walk(L, NA(extra.v[b + 2 + i]), IL_READ); return;
	case N_LOOP: il_walk(L, a, IL_READ); return;
	case N_WHILE: il_walk(L, a, IL_READ); il_walk(L, extra.v[b], IL_READ); return;
	case N_FOR: { u32 nv = extra.v[a]; il_walk(L, extra.v[a + 1 + nv], IL_READ); il_walk(L, extra.v[a + 2 + nv], IL_READ); return; }
	case N_ORELSE: il_walk(L, a, IL_READ); il_walk(L, extra.v[b + 2], IL_READ); return;
	case N_BLOCKEXPR: il_walk(L, extra.v[a + 1 + extra.v[a]], IL_READ); return;
	case N_NONE: case N_INT: case N_FLOAT: case N_STR: case N_EMBED: case N_CHAR: case N_BOOL: case N_QUAL: case N_TYPEREF:
	case N_BREAK: case N_CONTINUE: case N_SIZEOF: case N_CALLER_LOCATION: case N_USE:
		return;
	default: L->bad = 1; return;   /* a node this walk does not know: say nothing */
	}
}
/* ---- a let mut that stays mut long after its last change: settle it in one expression ---- */

/* one let mut of the block: the statements that last changed and last read it */
typedef struct { u32 d, let_at, change_at, use_at; int escape; } MutSlot;
/* one walk over the block's statements serves every let mut in it. stmt: the statement walked; kept: inside a &mut
   that is not handed straight to a call; bad: a node this walk does not know */
typedef struct { MutSlot *slots; u32 stmt; int kept, bad; } MutLint;
static VecU32 ml_slot;   /* by declaration: 1 + its slot while its block is walked, else 0 */
static void ml_walk(MutLint *L, u32 n, int write, int arg);
static void ml_list(MutLint *L, u32 first, u32 count, int arg) { for (u32 i = 0; i < count; i++) ml_walk(L, extra.v[first + i], 0, arg); }
/* mut Jump(ranges = snap.ranges): the callee writes through what its copy shares, so each place the value is made
   of is written as a marked place is. The mut-parameter check asks for exactly these places to be writable */
static MutLint *ml_marked;
static int ml_marked_source(u32 n, u32 tok) {
	if (n == NONE) return 0;
	if (!is_place(n)) return value_sources(n, ml_marked_source, tok);
	if (node_type[n] != NONE && type_shares_mut(node_type[n])) ml_walk(ml_marked, n, 1, 0);
	return 0;
}
/* write: 1 n is written (set, &mut, a mut argument), 2 n is the base of a part read (x.f, x[i], *x), 0 read whole;
   arg: n is handed straight to a call, so a &mut of it ends there */
static void ml_walk(MutLint *L, u32 n, int write, int arg) {
	if (n == NONE) return;
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_IDENT: {
		u32 d = node_ref[n];
		if (d >= ml_slot.n || !ml_slot.v[d]) return;
		MutSlot *s = &L->slots[ml_slot.v[d] - 1];
		if (L->kept) { s->escape = 1; return; }   /* a &mut kept somewhere: the writes go on through it */
		s->use_at = L->stmt;
		/* a value holding a *mut, used whole, stays writable only through a let mut: that use needs the mut */
		if (write == 1 || (write == 0 && (types.v[decls.v[d].type].flags & TF_HAS_MUT))) s->change_at = L->stmt;
		return;
	}
	case N_FIELDX: case N_DEREF: case N_INDEX: {
		/* a part holding a *mut, used whole, needs the root's mut as much as the root does */
		int part = write ? write : node_type[n] != NONE && (types.v[node_type[n]].flags & TF_HAS_MUT) ? 1 : 2;
		ml_walk(L, a, part, 0);
		if (NK(n) == N_INDEX) ml_walk(L, b, 0, 0);
		return;
	}
	case N_SET: ml_walk(L, a, 1, 0); ml_walk(L, b, 0, 0); return;
	case N_ADDR:
		if (!(NF(n) & F_MUT)) { ml_walk(L, a, 0, 0); return; }
		{
			int kept = L->kept;
			L->kept = kept || !arg;
			ml_walk(L, a, 1, 0);
			L->kept = kept;
		}
		return;
	case N_MARK:
		ml_walk(L, a, !(NX(n) & MARK_OWN), arg);
		if (!(NX(n) & MARK_OWN) && !is_place(a)) { ml_marked = L; value_sources(a, ml_marked_source, NT(n)); }
		return;
	case N_NAMED: ml_walk(L, a, write, arg); return;
	case N_DOTCALL: case N_CALL: {
		TypeId t = node_type[n];
		int keeps = t != NONE && (types.v[t].flags & TF_HAS_MUT);   /* a pointer back may reach into the argument */
		ml_walk(L, a, 0, NK(n) == N_DOTCALL && !keeps);
		ml_list(L, b + 1, extra.v[b], !keeps);
		return;
	}
	case N_BIN: ml_walk(L, a, 0, 0); ml_walk(L, b, 0, 0); return;
	case N_UN: case N_UNSAFE: case N_ALLOC: case N_RETURN: case N_EXPRSTMT: case N_LET:
		ml_walk(L, a, 0, 0); return;
	case N_CAST: case N_IS: ml_walk(L, b, 0, 0); return;
	case N_BLOCK: case N_ARRAYLIT: case N_ANONLIT: ml_list(L, a, b, 0); return;
	case N_FIXEDLIT: ml_list(L, b + 2, extra.v[b + 1], 0); return;
	case N_IF: ml_walk(L, a, 0, 0); ml_walk(L, extra.v[b], 0, 0); ml_walk(L, extra.v[b + 1], 0, 0); return;
	case N_IFLET: ml_walk(L, extra.v[a], 0, 0); ml_walk(L, extra.v[a + 1], 0, 0); ml_walk(L, extra.v[a + 2], 0, 0); ml_walk(L, extra.v[a + 4], 0, 0); return;
	case N_IFAS: ml_walk(L, AS_LET(n), 0, 0); ml_walk(L, a, 0, 0); ml_walk(L, extra.v[b + 1], 0, 0); ml_walk(L, extra.v[b + 2], 0, 0); ml_walk(L, extra.v[b + 3], 0, 0); return;
	case N_MATCH: ml_walk(L, AS_LET(n), 0, 0); ml_walk(L, a, 0, 0); for (u32 i = 0; i < extra.v[b + 1]; i++) ml_walk(L, NA(extra.v[b + 2 + i]), 0, 0); return;
	case N_LOOP: ml_walk(L, a, 0, 0); return;
	case N_WHILE: ml_walk(L, a, 0, 0); ml_walk(L, extra.v[b], 0, 0); return;
	case N_FOR: { u32 nv = extra.v[a]; ml_walk(L, extra.v[a + 1 + nv], 0, 0); ml_walk(L, extra.v[a + 2 + nv], 0, 0); return; }
	case N_ORELSE: ml_walk(L, a, 0, 0); ml_walk(L, extra.v[b + 2], 0, 0); return;
	case N_BLOCKEXPR: ml_walk(L, extra.v[a + 1 + extra.v[a]], 0, 0); return;
	case N_NONE: case N_INT: case N_FLOAT: case N_STR: case N_EMBED: case N_CHAR: case N_BOOL: case N_QUAL: case N_TYPEREF:
	case N_BREAK: case N_CONTINUE: case N_SIZEOF: case N_CALLER_LOCATION: case N_USE:
		return;
	default: L->bad = 1; return;   /* a node this walk does not know: say nothing */
	}
}
static VecU32 mut_lint_said;   /* the let tokens reported: a generic's instances share them */
/* the statements of a checked block: a let mut never changed (an error), or last read MUT_SETTLED or more of the
   block's statements past its last change (a warning). Statements are counted, not lines, so a comment, a blank
   line or pomar fmt never turns it on or off. A &mut of it kept anywhere says nothing: the writes go on through it. */
enum { MUT_SETTLED = 5 };
static void lint_mut_scope(u32 blk) {
	u32 first = NA(blk), cnt = NB(blk), nslots = 0;
	for (u32 i = 0; i < cnt; i++) {
		u32 let = extra.v[first + i];
		if (NK(let) == N_LET && (NF(let) & F_MUT)) nslots++;
	}
	if (!nslots) return;
	TmpMark mark = tmp_mark();
	MutSlot *slots = (MutSlot *)tmp_take(nslots * (u32)(sizeof(MutSlot) / sizeof(u32)));
	while (ml_slot.n < decls.n) vpush(ml_slot, 0);
	nslots = 0;
	for (u32 i = 0; i < cnt; i++) {
		u32 let = extra.v[first + i];
		if (NK(let) != N_LET || !(NF(let) & F_MUT) || node_ref[let] == NONE) continue;
		u32 d = node_ref[let];
		if (decls.v[d].kind != D_LOCAL || !(decls.v[d].flags & DF_MUT) || ml_slot.v[d]) continue;
		MutSlot s = {d, i, i, i, 0};
		slots[nslots++] = s;
		ml_slot.v[d] = nslots;
	}
	MutLint L = {slots, 0, 0, 0};
	u32 last_bad = 0;   /* a statement the walk could not read: nothing is said of the lets before it */
	for (u32 j = nslots ? slots[0].let_at + 1 : cnt; j < cnt; j++) {
		L.stmt = j; L.bad = 0;
		ml_walk(&L, extra.v[first + j], 0, 0);
		if (L.bad) last_bad = j;
	}
	for (u32 k = 0; k < nslots; k++) ml_slot.v[slots[k].d] = 0;   /* before a report: one may end the check */
	for (u32 k = 0; k < nslots; k++) {
		MutSlot *s = &slots[k];
		u32 i = s->let_at, last_change = s->change_at, last_use = s->use_at, let = extra.v[first + i];
		if (s->escape || i < last_bad) continue;
		if (last_change != i && last_use < last_change + MUT_SETTLED) continue;
		u32 said = 0;
		while (said < mut_lint_said.n && mut_lint_said.v[said] != NT(let)) said++;
		if (said < mut_lint_said.n) continue;
		vpush(mut_lint_said, NT(let));
		u32 cl, ul, c;
		tok_pos(NT(extra.v[first + last_change]), &cl, &c);
		tok_pos(NT(extra.v[first + last_use]), &ul, &c);
		const char *x = str_of(decls.v[s->d].name);
		if (last_change == i)
			error_at(NT(let), "%s is let mut but never changed: declare it let", x);
		else
			warn_at(NT(let), "%s stays mut after its last change (line %u) and is read until line %u, %u statements on: settle it in one expression, let %s = { ... }",
				x, cl, ul, last_use - last_change, x);
	}
	tmp_release(mark);
}

static VecU32 idx_lint_said;   /* the for tokens warned about: a generic's instances share them */
/* n: a checked for i in iter { body }, i declared as ivar */
static void lint_index_loop(u32 n, u32 iter, u32 body, u32 ivar) {
	if (NX(iter) != T_DOTDOT || NK(NA(iter)) != N_INT || nums.v[NA(NA(iter))] != 0) return;
	u32 len = NB(iter);
	if (NK(len) != N_DOTCALL || extra.v[NB(len)] != 0 || strcmp(str_of(TOKSTR(NT(len))), "len")) return;
	u32 xs = NA(len);
	if (!is_path(xs) || NK(xs) == N_QUAL) return;
	TypeId t = node_type[xs];
	if (t == NONE) return;
	int via_ptr = TK(t) == TY_PTR;
	if (via_ptr) t = types.v[t].a;
	int k = TK(t);
	if (k != TY_ARRAY && k != TY_SLICE && k != TY_FIXED) return;
	if (mods.v[toks.v[NT(n)].mod].is_std) return;
	IdxLint L = {xs, ivar, 0, 0, 0, 0, 0};
	il_walk(&L, body, IL_READ);
	if (L.bad || !L.hits) return;   /* a count to xs.len() that never reads xs: nothing to say */
	for (u32 i = 0; i < idx_lint_said.n; i++) if (idx_lint_said.v[i] == NT(n)) return;
	vpush(idx_lint_said, NT(n));
	const char *x = arg_text(xs), *iv = str_of(decls.v[ivar].name);
	/* an element that is a pointer itself is copied, for x in xs, and written through as for mut x in xs. Only a loop
	   that stores another pointer in the array needs the slot, where the pointer is reached as (*slot).f */
	int ptr_elems = TK(types.v[t].a) == TY_PTR;
	int by_copy = ptr_elems && !L.whole;
	const char *el = ptr_elems && L.whole ? "slot" : strcmp(iv, "x") ? "x" : "v";   /* the element's name in the hint, not the index's */
	const char *src = by_copy ? "" : L.wrote ? (via_ptr ? "mut " : "&mut ") : (via_ptr ? "" : "&");
	char then[64] = "";
	if (L.whole) snprintf(then, sizeof then, ptr_elems ? ", and (*%s).f for a field" : ", and set *%s = ...", el);
	warn_at(NT(n), "%s only reaches %s[%s]: write for %s%s in %s%s%s", iv, x, iv, L.wrote || (by_copy && L.mut_copy) ? "mut " : "", el, src, x, then);
}

/* ---- a loop that fills an Array with one push per element ---- */

/* Expressions that can be moved into a mapping block. Keep exits, addresses into the loop's
   locals, and reads of the Array being built in the original loop. */
static int push_expr_ok(u32 n, u32 dst, u32 elem) {
	if (same_place(n, dst)) return 0;
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_IDENT:
	case N_QUAL: case N_TYPEREF: case N_INT: case N_CHAR: case N_STR: case N_FLOAT: case N_BOOL: case N_NONE: return 1;
	case N_ADDR:
		if ((NF(n) & F_UNSAFEFN) || place_local_root(a) == elem) return 0;
		/* fall through */
	case N_FIELDX: case N_DEREF: case N_UN: case N_NAMED: case N_MARK: return push_expr_ok(a, dst, elem);
	case N_BIN: case N_INDEX: return push_expr_ok(a, dst, elem) && push_expr_ok(b, dst, elem);
	case N_CAST: return push_expr_ok(b, dst, elem);
	case N_ORELSE: return extra.v[b] == ORELSE_EXPR && push_expr_ok(a, dst, elem) && push_expr_ok(extra.v[b + 2], dst, elem);
	case N_IF:
		return (NF(n) & F_THENFORM) && extra.v[b + 1] != NONE && push_expr_ok(a, dst, elem) &&
			push_expr_ok(extra.v[b], dst, elem) && push_expr_ok(extra.v[b + 1], dst, elem);
	case N_CALL: case N_DOTCALL:
		if (!push_expr_ok(a, dst, elem)) return 0;
		a = b + 1; b = extra.v[b];
		/* fall through */
	case N_ARRAYLIT:
		for (u32 i = 0; i < b; i++) if (!push_expr_ok(extra.v[a + i], dst, elem)) return 0;
		return 1;
	default: return 0;
	}
}

/* The checked source, with the synthetic op::each call taken off an Iter. For the string
   block functions, method is the common stem of their collect and iterator forms. */
typedef struct { u32 base, sep; const char *method; } PushSource;
static int push_source(u32 n, int kind, u32 nv, PushSource *src) {
	u32 iter = extra.v[NA(n) + 1 + nv];
	if (kind == FK_ARRAY || kind == FK_FIXED) {
		src->base = extra.v[node_aux[n] + 2 + nv];
		return 1;
	}
	if (kind == FK_SPLIT) {
		src->base = extra.v[node_aux[iter] + 1];
		src->sep = extra.v[node_aux[iter] + 2];
		src->method = "split";
		return 1;
	}
	if (kind != FK_INLINE) return 0;
	Decl *fn = &decls.v[node_ref[iter]];
	src->base = extra.v[node_aux[iter]];
	if (fn->mod == prelude_mod) {
		const char *name = str_of(fn->name);
		if (!strcmp(name, "split") || !strcmp(name, "split_each")) {
			src->method = "split";
			src->sep = extra.v[node_aux[iter] + 1];
		} else if (!strcmp(name, "lines") || !strcmp(name, "split_whitespace")) src->method = name;
		else return 0;
		return 1;
	}
	return is_iter_type(node_type[src->base]) &&
		(fn->hook == std_hooks[H_EACH] || (nv == 2 && mods.v[fn->mod].is_std &&
			!strcmp(str_of(mods.v[fn->mod].std_name), "iterator") && !strcmp(str_of(fn->name), "each_indexed")));
}

/* The string API takes a Str separator. Render a literal byte as the same single byte in
   quotes, including quotes, backslashes and non-printing bytes. */
static char *push_separator(u32 sep, int byte) {
	if (!byte) return xstrdup(arg_text(sep));
	if (NK(sep) != N_CHAR && NK(sep) != N_INT) return xfmt("Str.from_bytes([%s])", arg_text(sep));
	unsigned b = (unsigned)nums.v[NA(sep)];
	if (b == '\n') return xstrdup("\"\\n\"");
	if (b == '\t') return xstrdup("\"\\t\"");
	if (b == '\r') return xstrdup("\"\\r\"");
	if (b == '"' || b == '\\') return xfmt("\"\\%c\"", b);
	if (b >= ' ' && b <= '~') return xfmt("\"%c\"", b);
	return xfmt("\"\\x%02x\"", b);
}

static void lint_push_loop(u32 n, u32 prev) {
	Module *mod = &mods.v[toks.v[NT(n)].mod];
	if (mod->is_std || lint_off(NT(n)) || node_aux[n] == NONE) return;
	u32 rec = node_aux[n], kind = extra.v[rec], nv = extra.v[rec + 1];
	u32 body = extra.v[NA(n) + 2 + nv];
	if (!nv || nv > 2 || NK(body) != N_BLOCK || NB(body) != 1) return;
	u32 stmt = extra.v[NA(body)];
	if (NK(stmt) != N_EXPRSTMT) return;
	u32 call = NA(stmt);
	if ((NK(call) != N_DOTCALL && NK(call) != N_CALL) || !(node_cfl[call] & C_BUILTIN) || node_ref[call] != BI_PUSH) return;
	size_t sl = strlen(std_dir);
	if (sl && !strncmp(mod->path, std_dir, sl) && mod->path[sl] == '/') return;   /* folder modules under std */
	u32 args = node_aux[call];
	if (args == NONE || extra.v[args] != 3) return;
	u32 recv = extra.v[args + 1], alloc = extra.v[args + 2], value = extra.v[args + 3];
	if ((NK(recv) != N_MARK && NK(recv) != N_ADDR) || (NF(recv) & F_UNSAFEFN)) return;
	u32 dst = NA(recv);
	if (!is_path(dst) || (NK(alloc) != N_MARK && NK(alloc) != N_ADDR) || !is_path(NA(alloc))) return;
	TypeId array = node_type[dst];
	if (TK(array) == TY_PTR) array = types.v[array].a;
	if (TK(array) != TY_ARRAY || type_is_own(types.v[array].a) || type_is_nocopy(types.v[array].a)) return;

	PushSource src = {NONE, NONE, NULL};
	if (!push_source(n, kind, nv, &src)) return;
	if (extra.v[NA(n) + nv] & MUT_BIT) return;
	u32 elem = extra.v[rec + 1 + nv];
	TypeId et = decls.v[elem].type;
	if (type_is_own(et) || type_is_nocopy(et)) return;
	/* dst and the allocator are evaluated once by extend. Neither may depend on a loop variable. */
	for (u32 i = 0; i < nv; i++) {
		u32 var = extra.v[rec + 2 + i];
		if (place_local_root(dst) == var || place_local_root(NA(alloc)) == var) return;
	}
	if (!push_expr_ok(src.base, dst, elem) || (src.sep != NONE && !push_expr_ok(src.sep, dst, elem))) return;
	int fresh = prev != NONE && NK(prev) == N_LET && NK(dst) == N_IDENT && node_ref[prev] == node_ref[dst];
	if (fresh) {
		u32 init = NA(prev);
		fresh = (node_cfl[init] & C_BUILTIN) && node_ref[init] == BI_WITH_CAP && node_aux[init] != NONE &&
			same_place(extra.v[node_aux[init] + 1], alloc);
		if (fresh) {
			/* Keep a computed reservation (and any effects of computing it) by appending in place. */
			u32 cap = extra.v[node_aux[init] + 2];
			fresh = NK(cap) == N_INT || is_path(cap) || ((node_cfl[cap] & C_BUILTIN) && node_ref[cap] == BI_LEN && node_aux[cap] != NONE &&
				is_path(extra.v[node_aux[cap] + 1]));
		}
	}
	int direct = NK(value) == N_IDENT && node_ref[value] == elem && et == types.v[array].a;
	/* extend_as has no index parameter. An existing Array may still use it if the index is unused. */
	u32 index = nv == 2 ? extra.v[rec + 2] : NONE;
	int uses_index = index != NONE && (decls.v[index].flags & DF_READ);
	if ((!fresh && uses_index) || !push_expr_ok(value, dst, elem)) return;
	if (src.method && !strcmp(src.method, "split_whitespace") && !(fresh && direct)) return;
	if (!lint_first(NT(n))) return;

	const char *text = node_str(src.base, 0, "src"), *out = arg_text(dst);
	char *allocator = xfmt("%s%s", NF(alloc) & F_UNSAFEFN ? "#unsafe " : "", node_str(alloc, 0, "mut allocator"));
	int grouped = NK(src.base) == N_ORELSE || NK(src.base) == N_IF || NK(src.base) == N_BIN || NK(src.base) == N_DEREF || NK(src.base) == N_ADDR;
	char *base = grouped ? xfmt("(%s)", text) : xstrdup(text);
	char *sep = src.sep == NONE ? NULL : push_separator(src.sep, kind == FK_SPLIT);
	if (src.method && fresh && direct) {
		warn_at(NT(n), "loop only pushes into %s: initialize it with %s.%s_collect(%s%s%s)",
			out, base, src.method, allocator, sep ? ", " : "", sep ? sep : "");
	} else {
		char *source;
		if (src.method) source = xfmt("%s.%s_iter(%s)", base, src.method, sep ? sep : "");
		else if (kind == FK_INLINE) source = TK(node_type[src.base]) == TY_PTR ? xfmt("(*%s)", base) : xstrdup(base);
		else if (fresh) source = xfmt("%s.iter()", base);
		else source = xstrdup(text);
		const char *x = str_of(decls.v[elem].name);
		char *block = direct ? xstrdup("") : xfmt(", { %s%s%s => %s }",
			uses_index ? str_of(decls.v[index].name) : "", uses_index ? ", " : "", x, node_str(value, 1, "..."));
		if (fresh) {
			const char *method = direct ? "into_array" : uses_index ? "map_indexed_into_array" : "map_into_array";
			warn_at(NT(n), "loop only pushes into %s: %sinitialize it with %s.%s(%s%s)%s", out,
				direct ? "" : "declare its Array type and ", source, method, allocator, block,
				kind == FK_INLINE && !src.method ? " (visits the iterator twice)" : "");
		} else warn_at(NT(n), "loop only pushes into %s: write mut %s.%s(%s, %s%s)",
			out, out, direct ? "extend" : "extend_as", allocator, source, block);
		free(block);
		free(source);
	}
	free(base);
	free(allocator);
	free(sep);
}

/* ---- check_for ---- */
/* for x in free(own a, ..) on a plain container: the "plain, a.free(..) is a call" error says it all, so the own mark and a missing own stay quiet */
static int release_plain(u32 arg, int is_map) {
	u32 in = arg;
	while (NK(in) == N_MARK || NK(in) == N_ADDR) in = NA(in);
	TypeId t = recv_type_peek(in);
	if (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
	if (t == NONE) return 0;
	int plain = is_map ? TK(t) == TY_MAP && !type_is_own(types.v[t].b) : TK(t) == TY_ARRAY && !type_is_own(types.v[t].a);
	if (plain) plain_own_said = NT(arg);
	return plain;
}

/* for x in a over own elements would copy them: the advice fits the source, as consume needs a local this
   function owns and *p is iterated by pointer as p */
static COLD void own_loop_advice(u32 iter) {
	u32 ptr = NK(iter) == N_DEREF ? NA(iter) : TK(node_type[iter]) == TY_PTR ? iter : NONE;
	if (ptr != NONE) {
		const char *p = arg_text(ptr);
		if (types.v[node_type[ptr]].b)
			error_at(NT(iter), "elements are own and %s is a pointer: for x in &*%s or for mut x in &mut *%s gives a pointer to each", p, p, p);
		else error_at(NT(iter), "elements are own and %s is a pointer: for x in &*%s gives a pointer to each", p, p);
		return;
	}
	int ex; u32 path = place_path(iter, &ex);
	if (!is_place(iter)) { error_at(NT(iter), "elements are own: for x in consume(own %s) hands them out", arg_text(iter)); return; }
	const char *a = arg_text(iter);
	char by_ptr[512];
	if (writable(iter)) snprintf(by_ptr, sizeof by_ptr, "for x in &%s or for mut x in &mut %s gives a pointer to each", a, a);
	else snprintf(by_ptr, sizeof by_ptr, "for x in &%s gives a pointer to each", a);
	if (path != NONE && ex) error_at(NT(iter), "elements are own: %s, for x in consume(own %s) hands them out", by_ptr, a);
	else error_at(NT(iter), "elements are own and %s is not this function's to consume: %s", a, by_ptr);
}

static void check_for(u32 n) {
	int errors_before = n_errors;
	u32 rec = NA(n);
	u32 nv = extra.v[rec];
	u32 vtoks[8];
	for (u32 i = 0; i < nv && i < 8; i++) vtoks[i] = extra.v[rec + 1 + i];
	u32 iter = extra.v[rec + 1 + nv], body = extra.v[rec + 2 + nv];
	StrId label = extra.v[rec + 3 + nv];
	int kind = -1;
	TypeId vtypes[4] = {TYPE_BAD, TYPE_BAD, TYPE_BAD, TYPE_BAD};
	int vflags[4] = {DF_RO, DF_RO, DF_RO, DF_RO};
	u32 cont = iter;
	int mutp = 0;
	StrId bname; int is_dot;
	int no_iter = 0;   /* the iterator was an error already: only the body is checked */
	int is_range = NK(iter) == N_BIN && (NX(iter) == T_DOTDOT || NX(iter) == T_DOTDOTEQ);
	int is_call = NK(iter) == N_CALL || NK(iter) == N_DOTCALL;
	/* a call's result is looped over like a binding, for v in m.values(), unless the call is the loop's source itself: an inline function, each, consume */
	if (!is_range && (!is_call || !iter_is_special(iter, &bname, &is_dot))) {
		u32 over = overload_iter(iter, rec + 1 + nv, nv >= 1 && (vtoks[nv - 1] & MUT_BIT));
		if (over == NONE) { no_iter = 1; kind = FK_RANGE; } else iter = over;
	}
	if (no_iter) {
	} else if (NK(iter) == N_BIN && (NX(iter) == T_DOTDOT || NX(iter) == T_DOTDOTEQ)) {
		kind = FK_RANGE;
		TypeId t = check_pair(NA(iter), NONE, NB(iter), NONE, NT(iter));
		if (!type_is_int(t) && TK(t) != TY_BAD) error_at(NT(iter), "a range needs integers");
		if (type_is_int(t) && is_lit(NA(iter)) && is_lit(NB(iter))) {
			CVal lo, hi;
			if (!const_eval(NA(iter), 0, t, &lo) && !const_eval(NB(iter), 0, t, &hi) && i128_lt(hi.i, lo.i))
				error_at(NT(iter), "a range counts upward; descending literal bounds are empty: use let mut i = start; while i > end { set i -= 1; ... }");
		}
		set_type(iter, t);
		vtypes[0] = t;
		if (nv != 1) error_at(NT(n), "a range gives one variable");
	} else if ((NK(iter) == N_CALL || NK(iter) == N_DOTCALL) && iter_is_special(iter, &bname, &is_dot)) {
		const char *nm = str_of(bname);
		int is_free = !strcmp(nm, "consume"), is_drain = !strcmp(nm, "drain"), is_split = !strcmp(nm, "split_byte");
		int is_each = !strcmp(nm, "each"), is_eachi = !strcmp(nm, "each_indexed");
		int builtin_name = is_free || is_drain || is_split || is_each || is_eachi;
		int user = 0;
		/* the declaration the callee names, when it is a #builtin fn of std */
		u32 bdecl = NONE;
		/* a bare name a use brings in: the declaration of the used module */
		u32 used = NONE;
		if (parsed_use && !is_dot && NK(NA(iter)) == N_IDENT && lookup_local(bname) == NONE && module_lookup(cur_mod, bname) == NONE)
			used = use_lookup(cur_mod, bname, NONE);
		if (is_dot) {
			TypeId rt = recv_type_peek(NA(iter)); u32 fd = lookup_for_call(iter, bname, rt);
			if (fd != NONE && (decls.v[fd].flags & DF_BUILTIN)) bdecl = fd;
		}
		else if (used != NONE) { if (decls.v[used].kind == D_FN && (decls.v[used].flags & DF_BUILTIN)) bdecl = used; }
		else if (NK(NA(iter)) == N_QUAL) {
			u32 m = qual_module(cur_mod, NA(NA(iter)));
			if (m != NONE) {
				u32 fd = module_lookup(m, NB(NA(iter)));
				if (fd != NONE && decls.v[fd].kind == D_FN && (decls.v[fd].flags & DF_BUILTIN)) bdecl = fd;
			}
		}
		else if (NK(NA(iter)) == N_IDENT && !builtin_name && lookup_local(bname) == NONE && module_lookup(cur_mod, bname) == NONE && extra.v[NB(iter)] > 0) {
			/* a bare prelude name, free(own m, ...): the first argument's type finds the builtin, as the dot form does */
			u32 a0 = extra.v[NB(iter) + 1];
			while (NK(a0) == N_MARK || NK(a0) == N_ADDR) a0 = NA(a0);
			u32 fd = lookup_fn_for_dot(bname, recv_type_peek(a0));
			if (fd != NONE && (decls.v[fd].flags & DF_BUILTIN)) bdecl = fd;
		}
		if (bdecl != NONE && decls.v[bdecl].aux2 == BI_FREE)   /* one builtin, two containers */
			kind = decls.v[bdecl].mod == prelude_array_mod ? FK_ARRAY_RELEASE : FK_MAP_RELEASE;
		else if (!builtin_name) user = 1;
		else if (bdecl != NONE) user = 0;
		else if (is_dot) {
			TypeId rt = recv_type_peek(NA(iter)); u32 fd = lookup_for_call(iter, bname, rt);
			if (fd != NONE && !(decls.v[fd].flags & DF_BUILTIN)) user = 1;
		}
		else if (NK(NA(iter)) != N_IDENT || module_lookup(cur_mod, bname) != NONE || used != NONE) user = 1;
		if (!user) {
			u32 rec = NB(iter), na = extra.v[rec] + is_dot, args[4];
			if (is_dot) args[0] = NA(iter);
			for (u32 i = is_dot; i < na && i < 4; i++) args[i] = extra.v[rec + 1 + i - is_dot];
			if (!na) { error_at(NT(iter), "%s needs an argument", nm); set_type(iter, TYPE_BAD); return; }
			node_cfl[iter] |= C_BUILTIN;
			if (kind == FK_MAP_RELEASE) {
				/* for k, v in free(own m, mut allocator): every own value handed out, then the tables go back */
				node_ref[iter] = BI_FREE;
				if (na != 2) error_at(NT(iter), "free takes the map and its allocator: free(own m, mut allocator)");
				if (!release_plain(args[0], 1) && (NK(args[0]) != N_MARK || NX(args[0]) != MARK_OWN)) error_at(NT(args[0]), "free consumes the map: free(own m, mut allocator)");
				TypeId c = check_value(args[0], NONE, MV_MOVE);
				node_cfl[args[0]] |= C_ADDR;
				if (!is_place(NK(args[0]) == N_MARK ? NA(args[0]) : args[0])) node_cfl[args[0]] |= C_TEMP;
				if (na >= 2) check_allocator_arg(args[1], nm);
				if (TK(c) == TY_MAP) {
					if (!type_is_own(types.v[c].b)) error_at(NT(iter), "%s is plain, nothing to hand out: m.free(mut allocator) is a call", type_str(c));
					vtypes[0] = types.v[c].a; vtypes[1] = types.v[c].b; vflags[1] = DF_MUT;
					if (nv != 2) error_at(NT(n), "free of a Map gives two variables: for k, v in free(own m, mut allocator)");
				} else if (TK(c) != TY_BAD) error_at(NT(iter), "free needs a Map, not %s", type_str(c));
				cont = args[0];
			} else if (kind == FK_ARRAY_RELEASE) {
				/* for x in free(own a, mut allocator): every own element handed out, then the buffer goes back */
				node_ref[iter] = BI_FREE;
				if (na != 2) error_at(NT(iter), "free takes the array and its allocator: free(own a, mut allocator)");
				if (!release_plain(args[0], 0) && (NK(args[0]) != N_MARK || NX(args[0]) != MARK_OWN)) error_at(NT(args[0]), "free consumes the array: free(own a, mut allocator)");
				TypeId c = check_value(args[0], NONE, MV_MOVE);
				node_cfl[args[0]] |= C_ADDR;
				if (!is_place(NK(args[0]) == N_MARK ? NA(args[0]) : args[0])) node_cfl[args[0]] |= C_TEMP;
				if (na >= 2) check_allocator_arg(args[1], nm);
				if (TK(c) == TY_ARRAY) {
					if (!type_is_own(types.v[c].a)) error_at(NT(iter), "%s is plain, nothing to hand out: a.free(mut allocator) is a call", type_str(c));
					vtypes[0] = types.v[c].a; vflags[0] = DF_MUT;
					if (nv != 1) error_at(NT(n), "free of an Array gives one variable: for x in free(own a, mut allocator)");
				} else if (TK(c) != TY_BAD) error_at(NT(iter), "free needs an Array, not %s", type_str(c));
				cont = args[0];
			} else if (is_free || is_drain) {
				kind = is_free ? FK_FREE : FK_DRAIN;
				node_ref[iter] = is_free ? BI_CONSUME : BI_DRAIN;
				if (na != 1) error_at(NT(iter), "%s takes the array", nm);
				TypeId c;
				if (is_free) {
					if (NK(args[0]) != N_MARK || NX(args[0]) != MARK_OWN) error_at(NT(args[0]), "consume consumes its argument: consume(own x)");
					c = check_value(args[0], NONE, MV_MOVE);
					node_cfl[args[0]] |= C_ADDR;
					if (!is_place(NK(args[0]) == N_MARK ? NA(args[0]) : args[0])) node_cfl[args[0]] |= C_TEMP;
				} else c = check_container_arg(args[0], 1, nm);
				if (TK(c) == TY_ARRAY) {
					if (!type_is_own(types.v[c].a)) error_at(NT(iter), "%s is plain, nothing to %s: its memory belongs to the arena", type_str(c), nm);
					vtypes[0] = types.v[c].a; vflags[0] = DF_MUT;
					if (nv != 1) error_at(NT(n), "%s gives one variable", nm);
				} else if (is_free && TK(c) == TY_MAP) {
					/* for k, v in consume(own m): the key, and the own value handed over */
					kind = FK_MAP_FREE;
					if (!type_is_own(types.v[c].b)) error_at(NT(iter), "%s is plain, nothing to consume: its memory belongs to the arena", type_str(c));
					vtypes[0] = types.v[c].a; vtypes[1] = types.v[c].b; vflags[1] = DF_MUT;
					if (nv != 2) error_at(NT(n), "consume of a Map gives two variables: for k, v in consume(own m)");
				} else if (is_free && TK(c) == TY_CHANNEL) {
					/* for message in consume(own channel): every message handed over until it is closed and empty */
					kind = FK_CHAN_FREE;
					if (!type_is_own(types.v[c].a)) error_at(NT(iter), "%s is plain, nothing to consume: for message in channel reads it", type_str(c));
					vtypes[0] = types.v[c].a; vflags[0] = DF_MUT;
					if (nv != 1) error_at(NT(n), "consume of a Channel gives one variable, the message");
				} else if (TK(c) != TY_BAD) error_at(NT(iter), "%s needs an Array%s, not %s", nm, is_free ? ", a Map or a Channel" : "", type_str(c));
				cont = args[0];
			} else if (is_split) {
				kind = FK_SPLIT;
				node_ref[iter] = BI_SPLIT;
				if (na != 2) error_at(NT(iter), "split_byte(s, sep)");
				if (na >= 1) check_value(args[0], TYPE_STR, MV_BORROW);
				if (na >= 2) check_value(args[1], TYPE_U8, MV_BORROW);
				vtypes[0] = TYPE_STR;
				cont = args[0];
			} else {
				/* explicit each / each_indexed: same as the plain forms */
				if (na != 1) error_at(NT(iter), "%s takes one container", nm);
				node_ref[iter] = is_each ? BI_EACH : BI_EACH_INDEXED;   /* the call names its std declaration */
				cont = args[0];
				iter = args[0];
				goto plain_iter;
			}
			u32 srec = extra.n, sn = na < 4 ? na : 4;
			vpush(extra, sn);
			for (u32 i = 0; i < sn; i++) vpush(extra, args[i]);
			node_aux[iter] = srec;
			set_type(iter, TYPE_NOTHING);
		} else {
			/* a user inline function */
			for_block_body = body; for_node_cur = n; for_paste = NONE;
			TypeId rt = check_call(iter, NONE); (void)rt;
			for_node_cur = NONE;
			u32 d = node_ref[iter];
			kind = FK_INLINE;
			if (d == NONE) return;   /* the call named no function and said so */
			if ((node_cfl[iter] & C_BUILTIN) || !(decls.v[d].flags & DF_INLINE)) {
				error_at(NT(iter), "for needs a range, a container, or a function whose last parameter is a #block"); return;
			}
			Sig *s = &sigs.v[decls.v[d].aux];
			TypeId bt = sparams.v[s->pstart + s->np - 1].type;
			if (TK(bt) != TY_BLOCK) { error_at(NT(iter), "the last parameter of %s is not a #block", str_of(decls.v[d].name)); return; }
			if (nv != types.v[bt].count) for_count_error(n, d, bt, nv);
			int own_block = 0;
			for (u32 k = 0; k < types.v[bt].count; k++)
				if (tfields.v[types.v[bt].fields + k].offset && type_is_own(tfields.v[types.v[bt].fields + k].type)) own_block = 1;
			u32 drec = extra.n;
			vpush(extra, (u32)FK_INLINE); vpush(extra, nv);
			for (u32 k = 0; k < nv; k++) vpush(extra, NONE);
			push_loop(LK_LOOP, label, 1); /* a labelled break may leave the whole for */
			u32 up = paste_up;
			if (for_paste != NONE) paste_up = for_paste;
			check_block_body(vtoks, nv, body, bt, 1, own_block, decls.v[d].name, NULL, NT(n), drec + 2);
			paste_up = up;
			pop_loop(NT(n), 1);
			node_aux[n] = drec;
			return;
		}
	} else {
	plain_iter:;
		TypeId c;
		/* `for mut p in &mut a` is the one way to get writable element pointers (`mut a` for a *mut a): the
		   variable says it is written, the iterator says what is written. mark: 1 mut a, 2 &mut a, 3 &a.
		   `for mut x in a`, no mark, writes nothing in a: x is a copy, and the body writes through the *mut it holds */
		int want_mut = nv >= 1 && (vtoks[nv - 1] & MUT_BIT);
		int mark = 0;
		if (NK(iter) == N_MARK && NX(iter) == MARK_MUT) mark = 1;
		else if (NK(iter) == N_ADDR) mark = (NF(iter) & F_MUT) ? 2 : 3;
		int unsafe_mark = mark == 2 && (NF(iter) & F_UNSAFEFN);   /* for mut x in #unsafe &mut g */
		if (mark == 1 || mark == 2) iter = NA(iter);   /* the mark is syntax: the container is typed without it */
		if (mark == 3 && want_mut) error_at(NT(iter), "&a is read-only: write &mut a");
		else if (!want_mut && (mark == 1 || mark == 2)) error_at(NT(iter), "write for mut p in &mut a");
		int by_copy = want_mut && mark == 0;
		if (by_copy) want_mut = 0;   /* the container is only read */
		if (NK(iter) == N_ADDR) {
			/* read-only element pointers */
			TypeId pt = check_expr(iter, NONE);
			c = TK(pt) == TY_PTR ? types.v[pt].a : TYPE_BAD;
			if (TK(c) == TY_ARRAY || TK(c) == TY_SLICE) kind = FK_ARRAY_PTR;
			else if (TK(c) == TY_FIXED) kind = FK_FIXED_PTR;
			else if (TK(c) == TY_MAP) kind = FK_MAP_PTR;
			else if (TK(c) == TY_STR || TK(c) == TY_STRING) {
				error_at(NT(iter), "a Str is not iterated: for b in s.as_bytes() for the bytes, for c in s.chars() for the code points"); kind = FK_STR;
			}
		} else {
			write_ctx = want_mut;   /* for mut writes into a place reached through a user index */
			global_ok = unsafe_mark;
			c = check_container_arg(iter, 0, "for");
			global_ok = 0;
			write_ctx = 0;
			TypeId it = node_type[iter];
			if (want_mut) {
				int isptr = TK(it) == TY_PTR;
				int ok = isptr ? types.v[it].b != 0 : (is_place(iter) && writable(iter));
				u32 g = !isptr && is_place(iter) ? global_root(iter) : NONE;
				if (g != NONE && mark == 2 && !unsafe_mark) {
					error_at(NT(iter), "%s is a global: write for mut x in #unsafe &mut %s", str_of(decls.v[g].name), arg_text(iter));
					ok = 1;
				}
				/* a Slice is a view: mut xs as &mut xs */
				if (mark == 1 && !isptr && TK(c) != TY_SLICE && TK(c) != TY_BAD) {
					error_at(NT(iter), "mut a needs a *mut pointer: write &mut a"); ok = 1;
				}
				else if (mark == 2 && isptr && TK(c) != TY_BAD) { error_at(NT(iter), "a is a pointer: write for mut p in mut a"); ok = 1; }
				int ro_view = TK(c) == TY_SLICE && types.v[c].b != 1;
				if (!ok && !ro_view && TK(c) != TY_BAD) {
					u32 r = place_root(iter);
					if (TK(it) == TY_PTR) error_at(NT(iter), "for mut needs a *mut, this is %s", type_str(it));
					else if (r != NONE) error_at(NT(iter), "for mut writes into %s: it must be let mut", str_of(decls.v[r].name));
					else error_at(NT(iter), "for mut needs a writable container");
				}
				mutp = 1;
				if (ro_view) error_at(NT(iter), "for mut cannot write into %s: its elements are read-only; a writable view is mut a.slice(i, j)", type_str(c));
				if (TK(c) == TY_ARRAY || TK(c) == TY_SLICE) kind = FK_ARRAY_PTR;
				else if (TK(c) == TY_FIXED) kind = FK_FIXED_PTR;
				else if (TK(c) == TY_MAP) { kind = FK_MAP_PTR; if (nv != 2) error_at(NT(n), "for k, mut v in &mut map: keys cannot be written"); }
				else if (TK(c) != TY_BAD) { error_at(NT(iter), "for mut cannot write into %s", type_str(c)); c = TYPE_BAD; }
			} else {
				if (TK(c) == TY_ARRAY || TK(c) == TY_SLICE) kind = FK_ARRAY;
				else if (TK(c) == TY_FIXED) kind = FK_FIXED;
				else if (TK(c) == TY_MAP) kind = FK_MAP;
				else if (TK(c) == TY_STR || TK(c) == TY_STRING) {
					error_at(NT(iter), "a Str is not iterated: for b in s.as_bytes() for the bytes, for c in s.chars() for the code points"); kind = FK_STR;
				}
				else if (TK(c) == TY_CHANNEL) kind = FK_CHAN;
			}
		}
		/* a rejected source: the variables stay TYPE_BAD, c has no element types to read */
		int rejected = kind < 0;
		if (rejected) {
			if (TK(c) == TY_BAD) {}
			else if (NK(iter) == N_ADDR && TK(c) == TY_PTR && NK(NA(iter)) == N_IDENT && TK(node_type[NA(iter)]) == TY_PTR)
				error_at(NT(iter), "%s is a pointer already: for x in %s copies the elements, for p in &*%s gives pointers",
				arg_text(NA(iter)), arg_text(NA(iter)), arg_text(NA(iter)));
			else error_at(NT(iter), "cannot iterate over %s", type_str(c));
			kind = FK_RANGE;
		}
		Type *ct = &types.v[c];
		if (rejected) {
		} else if (kind == FK_CHAN) {
			if (nv != 1) error_at(NT(n), "for over a Channel gives one variable, the message");
			vtypes[0] = ct->a;
			if (type_is_own(ct->a)) vflags[0] = DF_MUT;   /* an own message is the body's to consume */
		} else if (kind == FK_ARRAY || kind == FK_ARRAY_PTR || kind == FK_STR || kind == FK_FIXED || kind == FK_FIXED_PTR) {
			TypeId et = kind == FK_STR ? TYPE_U8 : ct->a;
			int own_refused = kind == FK_ARRAY && type_is_own(et);
			if (own_refused) own_loop_advice(iter);
			if ((kind == FK_ARRAY || kind == FK_FIXED) && type_is_nocopy(et))
				error_at(NT(iter), "%s cannot be copied: iterate by pointer, for x in &...", type_str(et));
			/* refused: the variable reads as the pointer the advice gives, so no "not consumed" follows */
			TypeId vt = (kind == FK_ARRAY_PTR || kind == FK_FIXED_PTR) ? type_ptr(et, mutp) : own_refused ? type_ptr(et, 0) : et;
			if (nv == 2) { vtypes[0] = TYPE_INT; vtypes[1] = vt; }
			else { vtypes[0] = vt; if (nv != 1) error_at(NT(n), "for gives one or two variables here"); }
		} else {
			if (kind == FK_MAP && nv == 2 && type_is_own(ct->b)) error_at(NT(iter), "values are own, use for k, v in &map or for k, mut v in &mut map");
			vtypes[0] = ct->a;
			vtypes[1] = kind == FK_MAP_PTR ? type_ptr(ct->b, mutp) : ct->b;
			if (nv < 1 || nv > 2) error_at(NT(n), "for over a Map gives k or k, v");
		}
		if (by_copy && !rejected && nv >= 1 && nv <= 2 && for_copy_check(iter, c, vtypes[nv - 1], kind))
			vflags[nv - 1] = DF_LOOPCOPY | (TK(node_type[iter]) == TY_PTR ? DF_LOOPCOPY_PTR : 0);
		/* mut goes on the last variable: an index or a key is no element to write through */
		for (u32 k = 0; k + 1 < nv && k < 4; k++)
			if (vtoks[k] & MUT_BIT) {
				error_at(NT(n), "only the last loop variable takes mut: write for %s, mut %s in ...", str_of(TOKSTR(vtoks[k] & ~MUT_BIT)),
					str_of(TOKSTR(vtoks[nv - 1] & ~MUT_BIT)));
				vtoks[k] &= ~MUT_BIT;
			}
		cont = iter;
	}
	/* builtin loops: the body is a loop body */
	u32 drec = extra.n;
	vpush(extra, (u32)kind); vpush(extra, nv);
	for (u32 k = 0; k < nv; k++) vpush(extra, NONE);
	vpush(extra, cont);
	int own_elems = kind == FK_FREE || kind == FK_DRAIN || kind == FK_MAP_FREE || kind == FK_MAP_RELEASE || kind == FK_CHAN_FREE || kind == FK_ARRAY_RELEASE;
	push_loop(own_elems ? LK_BLOCK : LK_LOOP, label, 1);
	LoopCtx *l = &loops.v[loops.n - 1];
	if (own_elems) l->own_block = 1;
	scope_push();
	/* An element pointer shares the buffer's lifetime. A copy can carry pointers stored in its elements. */
	int on_stack = 0;
	if (kind == FK_FIXED_PTR || kind == FK_ARRAY_PTR || kind == FK_ARRAY) on_stack = buffer_on_stack(cont, 0);
	else if (kind == FK_FIXED) on_stack = stack_addr(cont);
	for (u32 k = 0; k < nv && k < 4; k++) {
		u32 tk = vtoks[k] & ~MUT_BIT;
		int fl = (vtoks[k] & MUT_BIT) ? DF_MUT | (vflags[k] & (DF_LOOPCOPY | DF_LOOPCOPY_PTR)) : vflags[k];
		u32 d = declare_local(D_LOCAL, TOKSTR(tk), vtypes[k], tk, fl);
		if (on_stack && type_has_stack_view(vtypes[k])) decls.v[d].flags |= DF_STACKPTR;
		/* a pointer into the container's elements: the origin check follows it to the container */
		extra.v[drec + 2 + k] = d;
	}
	check_block(body);
	scope_pop(NT(body));
	pop_loop(NT(n), 1);
	node_aux[n] = drec;
	if (kind == FK_RANGE && !no_iter && nv == 1 && !(vtoks[0] & MUT_BIT) && n_errors == errors_before) lint_index_loop(n, iter, body, extra.v[drec + 2]);
}

/* ---- check_stmt: one case per statement ---- */

static void check_stmt(u32 n) { check_stmt_after(n, NONE); }

static void check_stmt_after(u32 n, u32 prev) {
	sema_tables_grow();
	switch (NK(n)) {
	case N_USE: declare_use(n, cur_mod, 0); break;
	case N_LET: check_let(n); break;
	case N_SET: check_set(n); break;
	case N_IF: check_if(n, NONE, 0); node_cfl[n] |= C_CHECKED; break;
	case N_MATCH: check_match(n, NONE, 0); node_cfl[n] |= C_CHECKED; break;
	case N_IFAS: check_ifas(n); break;
	case N_IFLET: check_iflet(n); break;
	case N_BLOCK: check_block(n); break;
	case N_LOOP: {
		push_loop(LK_LOOP, NB(n), 0);
		check_block(NA(n));
		pop_loop(NT(n), 0);
		break;
	}
	case N_WHILE: {
		u32 rec = NB(n);
		check_value(NA(n), TYPE_BOOL, MV_BORROW);
		lint_while_true(n);
		push_loop(LK_LOOP, extra.v[rec + 1], 1);
		check_block(extra.v[rec]);
		pop_loop(NT(n), 1);
		break;
	}
	case N_FOR: {
		int before = n_errors;
		check_for(n);
		if (n_errors == before) lint_push_loop(n, prev);
		break;
	}
	case N_BREAK: check_jump(n, 1); break;
	case N_CONTINUE: check_jump(n, 0); break;
	case N_RETURN: {
		for (u32 i = loops.n; i-- > 0;) if (loops.v[i].kind == LK_BLOCK && loops.v[i].own_block) {
			error_at(NT(n), "return would leave the remaining own values unconsumed"); break;
		}
		if (NA(n) != NONE) {
			if (fret == TYPE_NOTHING) {
				int in_block = 0;
				for (u32 i = 0; i < loops.n; i++) if (loops.v[i].kind == LK_BLOCK) in_block = 1;
				error_at(NT(n), "%s returns nothing%s", fsig ? str_of(decls.v[sigs.v[fsig_id].decl].name) : "this",
				in_block ? "; return in an inline block leaves the enclosing function; a block's value is its last expression" : "");
			}
			lint_returned = NA(n);
			TypeId t = check_value(NA(n), fret == TYPE_NOTHING ? NONE : fret, MV_RET);
			return_twice(NA(n));
			check_launder(NA(n), t, NT(NA(n)));   /* the caller may bind the result let mut */
			check_stack_escape(NA(n), t, NONE, NT(n));
		} else if (fret != TYPE_NOTHING && fret != TYPE_BAD && !type_void_result(fret))
			error_at(NT(n), "return needs a value of type %s", type_str(fret));
		check_consumed_from(0, NT(n), "before return");
		reach = 0;
		break;
	}
	case N_EXPRSTMT: {
		u32 e = NA(n);
		TypeId t;
		if (NK(e) == N_IF) t = check_if(e, NONE, 0);
		else if (NK(e) == N_MATCH) t = check_match(e, NONE, 0);
		else if (NK(e) == N_CALL && NK(NA(e)) == N_IDENT && NA(NA(e)) == bi_ids[BI_DUMP]) {   /* #dump e as a statement */
			u32 ds = dump_stmt_node; dump_stmt_node = e;
			t = check_expr(e, NONE);
			dump_stmt_node = ds;
		}
		else t = check_expr(e, NONE);
		node_cfl[e] |= C_CHECKED;
		if (reach && type_is_own(t) && NK(e) != N_MARK && NK(e) != N_IF && NK(e) != N_MATCH && !(NF(e) & F_DUMP)) {
			if (is_place(e)) error_at(NT(e), "this value is not used");
			else error_at(NT(e), "result not consumed");
		} else if (reach && must_handle(t) && !is_place(e) && NK(e) != N_IF && NK(e) != N_MATCH && !(NF(e) & F_DUMP)) error_at(NT(e), "%s", result_dropped(t));
		break;
	}
	default: error_at(NT(n), "expected a statement"); break;
	}
}
