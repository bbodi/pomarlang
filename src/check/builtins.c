/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Builtins
 * ====================================================================== */

/* ---- operands ---- */

static TypeId arith_unify(u32 a, TypeId ta, u32 b, TypeId tb, u32 tok) {
	if (ta == tb) return ta;
	if (TK(ta) == TY_BAD || TK(tb) == TY_BAD) return TYPE_BAD;
	if (TK(ta) == TY_NEVER) return tb;
	if (TK(tb) == TY_NEVER) return ta;
	if (type_is_num(ta) && type_is_num(tb)) {
		if (widen_ok(ta, tb)) { conv_set(a, tb); return tb; }
		if (widen_ok(tb, ta)) { conv_set(b, ta); return ta; }
	}
	/* #cast converts numbers, bools and pointers: it is no help with a struct or an enum */
	int castable = (type_is_num(ta) || TK(ta) == TY_BOOL || TK(ta) == TY_PTR) &&
		(type_is_num(tb) || TK(tb) == TY_BOOL || TK(tb) == TY_PTR);
	error_at(tok, castable ? "mixed types %s and %s, use #cast" : "mixed types %s and %s", type_str(ta), type_str(tb));
	return TYPE_BAD;
}

static int is_untyped(u32 b);

/* an operand: the hint types a literal or an untyped constant, nothing is converted yet */
static TypeId check_operand(u32 n, TypeId hint) {
	TypeId t = check_expr(n, is_untyped(n) || NK(n) == N_IDENT || NK(n) == N_QUAL ? hint : NONE);
	if (reach && type_is_own(t) && !is_place(n) && NK(n) != N_MARK) error_at(NT(n), "result not consumed");
	return t;
}

/* check two operands, the literal one after the other so it takes its type; ta is the left one's type
   when it was checked already (NONE otherwise) */
static TypeId check_pair(u32 a, TypeId ta, u32 b, TypeId exp, u32 tok) {
	TypeId tb;
	if (ta != NONE) tb = check_operand(b, type_is_num(ta) ? ta : NONE);
	else if (is_untyped(a) && is_untyped(b)) { ta = check_operand(a, lit_target(exp)); tb = check_operand(b, lit_target(exp) != NONE ? lit_target(exp) : ta); }
	else if (is_untyped(a)) { tb = check_operand(b, lit_target(exp)); ta = check_operand(a, type_is_num(tb) ? tb : NONE); }
	else { ta = check_operand(a, lit_target(exp)); tb = check_operand(b, type_is_num(ta) ? ta : NONE); }
	/* an int literal next to a float operand becomes a float literal of that type */
	return arith_unify(a, ta, b, tb, tok);
}

static int op_overloadable(TypeId t);


/* ---- printing: print, println, eprintln, fmt and panic take values and write each through its core::fmt ---- */
u32 pr_writer_type = NONE;


static void print_init(void) {
	if (pr_writer_type != NONE) return;
	u32 d = module_lookup(prelude_string_mod, intern_c("Writer"));
	if (d != NONE) pr_writer_type = decls.v[d].type;
}

/* Builtin operations emit a direct call with the value's ABI. Resolve its
   concrete instance here as these calls have no ordinary argument AST. */
static u32 value_impl(enum HookKind hook, TypeId t) {
	u32 d = std_impl(hook, t);
	if (d == NONE) return NONE;
	TypeId args[16]; memset(args, 0xff, sizeof args);
	TypeId value = types.v[t].flags & TF_VARIANT ? types.v[t].a : t;
	if (!hook_match(hook_params.v[decls.v[d].aux2], value, args)) return NONE;
	if (!(decls.v[d].flags & DF_GENERIC)) return d;
	u32 count = extra.v[decl_tparams(d, NULL)];
	if (!all_bound(d, args, count, decls.v[d].tok, NULL)) return NONE;
	return instantiate_fn(d, args, count, decls.v[d].tok);
}

/* ---- the default printing: a value with no core::fmt prints as source would write it ---- */
VecU32 deffmt_types, deffmt_first, deffmt_ops;
VecU32 sort_cmps;   /* pairs: a sort, min, max or clamp call node, the op::cmp it orders by */
VecU32 opt_eqs;     /* pairs: an o == p or o == some(v) node, the op::eq that compares the values inside */
VecU32 key_ops;     /* triples: a Map key part with an op::eq, that op::eq, its op::hash: the key table calls them */
u8 *deffmt_live;
static u32 deffmt_of(TypeId t);

/* how a part of a composite prints (a field, an element, a payload): as at the top, except a Str quoted,
   and everything has some text; NONE for what has none (a #block) */
static u32 part_op(TypeId t) {
	Type *ty = &types.v[t];
	if (type_is_int(t)) return PR_BI | (type_is_signed(t) || ty->size < 8 ? PR_INT : PR_U64);
	switch (ty->kind) {
	case TY_F64: return PR_BI | PR_F64;
	case TY_F32: return PR_BI | PR_F32;
	case TY_BOOL: return PR_BI | PR_BOOL;
	case TY_STR: case TY_STRING: return PR_BI | PR_QSTR;
	case TY_PTR: return PR_BI | PR_HEX;
	case TY_FNPTR: return PR_BI | PR_FN;
	case TY_THREAD: case TY_CHANNEL: return PR_BI | PR_OPAQUE;
	default: break;
	}
	u32 d = op_overloadable(t) ? value_impl(H_FMT, t) : NONE;
	if (d != NONE) { mark_fn_used(d); return d; }
	/* a name alone: a payload-less enum and its variants (Green), an error (NotFound); a variant of an enum
	   with payloads prints qualified, Packet.Empty, through the default printer */
	ty = &types.v[t];
	if (type_payloadless(t) || (ty->kind == TY_STRUCT && (ty->flags & TF_ERROR) && ty->count == 0)) return PR_NAME;
	/* an error set prints the error it holds as that error prints alone; its name when each one prints a name */
	if (ty->kind == TY_ERRSET) {
		for (u32 i = 0; i < types.v[t].count; i++)
			if (part_op(tfields.v[types.v[t].fields + i].type) != PR_NAME) return deffmt_of(t);
		return PR_NAME;
	}
	if (ty->kind == TY_STRUCT && (ty->flags & TF_VARIANT) && ty->count == 0 && type_payloadless(ty->a)) return PR_NAME;
	switch (ty->kind) {
	case TY_STRUCT: case TY_ENUM: case TY_OPT: case TY_RESULT: case TY_ARRAY: case TY_SLICE: case TY_FIXED: case TY_MAP: return deffmt_of(t);
	default: return NONE;
	}
}

/* PR_DEF | k for t, registered with the ops of its parts the first time: the fields of a struct, each variant
   of an enum (a variant prints as the struct it is), the payload of ?T, ok and err, the element, key and value */
static u32 deffmt_of(TypeId t) {
	for (u32 k = 0; k < deffmt_types.n; k++) if (deffmt_types.v[k] == t) return PR_DEF | k;
	u32 k = deffmt_types.n;
	vpush(deffmt_types, t); vpush(deffmt_first, NONE);   /* registered first: a part may be t itself again */
	TmpMark mark = tmp_mark();
	u32 n = deffmt_nparts(t), *ops = tmp_take(n + 1);
	for (u32 i = 0; i < n; i++) {
		TypeId pt;
		switch (TK(t)) {
		case TY_STRUCT: pt = tfields.v[types.v[t].fields + i].type; break;
		case TY_ENUM: case TY_ERRSET: pt = tfields.v[types.v[t].fields + i].type; break;
		case TY_RESULT: case TY_MAP: pt = i ? types.v[t].b : types.v[t].a; break;
		default: pt = types.v[t].a; break;
		}
		ops[i] = TK(t) == TY_ENUM ? deffmt_of(pt) : part_op(pt);
	}
	deffmt_first.v[k] = deffmt_ops.n;
	for (u32 i = 0; i < n; i++) vpush(deffmt_ops, ops[i]);
	tmp_release(mark);
	return PR_DEF | k;
}

/* how a value of type t prints: PR_BI | kind for the builtin types, whose text codegen makes in place;
   the type's own core::fmt otherwise; PR_NAME for a payload-less enum, whose tag's name is printed; PR_DEF | k
   for the rest, printed as source writes it; NONE after an error */
static u32 fmt_decl_for(TypeId t, u32 tok) {
	Type *ty = &types.v[t];
	if (ty->kind == TY_BAD) return NONE;
	if (type_is_int(t)) return PR_BI | (type_is_signed(t) || ty->size < 8 ? PR_INT : PR_U64);
	if (ty->kind == TY_F64) return PR_BI | PR_F64;
	if (ty->kind == TY_F32) return PR_BI | PR_F32;
	if (ty->kind == TY_BOOL) return PR_BI | PR_BOOL;
	if (ty->kind == TY_TEXT) return PR_BI | PR_TEXT;
	if (ty->kind == TY_STR || ty->kind == TY_STRING) return PR_BI | PR_STR;
	if (ty->kind == TY_PTR) return PR_BI | PR_HEX;
	u32 d = op_overloadable(t) ? value_impl(H_FMT, t) : NONE;   /* a variant value finds its enum's */
	if (d != NONE) {
		mark_fn_used(d);
		return d;
	}
	u32 op = part_op(t);
	if (op == NONE) error_at(tok, "%s cannot be formatted: add #impl(core::fmt)", type_str(t));
	return op;
}

/* ops gets the core::fmt of each argument; a nested print inside an argument has its own */
static void check_print_args(u32 *call_args, u32 call_nargs, u32 *ops) {
	print_init();
	for (u32 i = 0; i < call_nargs; i++) {
		u32 a = call_args[i];
		u32 old = text_node; text_node = a;
		TypeId t = check_value(a, NONE, MV_BORROW); text_node = old;
		ops[i] = fmt_decl_for(t, NT(a));
	}
}

/* ---- power assert: a failing assert shows the value of each named part of its condition ----
   The record after an assert's arguments: [condition text, n, then per part: node, core::fmt, conditional, text].
   A part is an operand of a comparison, a name, a field, a call or an index; conditional when an and/or
   may skip it. Each part's node gets C_CAPTURE, and gen keeps its value as it is computed. */
#define ACAP_MAX 32
typedef struct { u32 node, op, cond, text; } ACap;
typedef struct { ACap v[ACAP_MAX]; u32 n; u32 root; } ACaps;

static int tok_real(u32 t) { return t < toks.n && !toks.v[t].pad; }
/* The run of source tokens t is in: a module's, or a lazily lexed std body's. Each ends with its own EOF. */
static u32 run_start(u32 t) {
	u32 mi = toks.v[t].mod;
	if (t >= mods.v[mi].tok_first && t < mods.v[mi].tok_end) return mods.v[mi].tok_first;   /* the file's run: no walk */
	while (t > 0 && toks.v[t - 1].mod == mi && tok_real(t - 1) && toks.v[t - 1].kind != T_EOF) t--;
	return t;
}
static u32 run_end(u32 t) {
	u32 mi = toks.v[t].mod;
	if (t >= mods.v[mi].tok_first && t < mods.v[mi].tok_end) return mods.v[mi].tok_end;
	while (t + 1 < toks.n && toks.v[t + 1].mod == mi && tok_real(t + 1) && toks.v[t].kind != T_EOF) t++;
	return t + 1;
}
static void span_tok(u32 t, u32 *lo, u32 *hi) {
	if (!tok_real(t)) return;   /* the checker's own tokens, from a rewrite */
	if (*lo == NONE || t < *lo) *lo = t;
	if (*hi == NONE || t > *hi) *hi = t;
}
/* the first and last token of the expression n, for the kinds a condition holds */
static void span_of(u32 n, u32 *lo, u32 *hi) {
	if (n == NONE) return;
	span_tok(NT(n), lo, hi);
	switch (NK(n)) {
	case N_QUAL: span_tok(NT(n) - 2, lo, hi); break;   /* NT is the name after mod:: */
	case N_TYPEREF: {   /* NT is the type's name: a mod:: before it, a .Variant after it */
		u32 t = NT(n);
		if (t >= 2 && toks.v[t - 1].kind == T_COLONCOLON && toks.v[t - 2].kind == T_IDENT) span_tok(t - 2, lo, hi);
		while (t + 2 < toks.n && toks.v[t + 1].kind == T_DOT && toks.v[t + 2].kind == T_TIDENT) t += 2;
		span_tok(t, lo, hi);
		break;
	}
	case N_FIELDX: case N_UN: case N_MARK: case N_ADDR: case N_DEREF: case N_NAMED: case N_UNSAFE: case N_EXPRSTMT: span_of(NA(n), lo, hi); break;
	case N_ORELSE: span_of(NA(n), lo, hi); if (extra.v[NB(n)] == ORELSE_EXPR) span_of(extra.v[NB(n) + 2], lo, hi); break;
	case N_INDEX: case N_BIN: span_of(NA(n), lo, hi); span_of(NB(n), lo, hi); break;
	case N_CAST: case N_IS: span_of(NB(n), lo, hi); break;
	case N_FIXEDLIT: {   /* NT is the [ of [N]T: the elements (or the fill) reach the list's brackets */
		u32 rec = NB(n), cnt = extra.v[rec] ? extra.v[rec + 1] : 1;
		if (cnt) span_of(extra.v[rec + 2 + cnt - 1], lo, hi);
		break;
	}
	case N_IF: span_of(NA(n), lo, hi); if (NB(n) != NONE) { span_of(extra.v[NB(n)], lo, hi); span_of(extra.v[NB(n) + 1], lo, hi); } break;
	case N_CALL: case N_DOTCALL: {
		span_of(NA(n), lo, hi);
		u32 rec = NB(n), na = extra.v[rec];
		for (u32 i = 0; i < na; i++) if (NK(extra.v[rec + 1 + i]) != N_BLOCKEXPR) span_of(extra.v[rec + 1 + i], lo, hi);   /* a block's braces stay out */
		break;
	}
	}
}
static int tk_open(u32 t) { int k = toks.v[t].kind; return k == T_LPAREN || k == T_LBRACK; }
static int tk_close(u32 t) { int k = toks.v[t].kind; return k == T_RPAREN || k == T_RBRACK; }
/* the source text of n: its tokens, widened to the brackets they leave open; whole: up to the
   comma or bracket that ends the argument n is; 2: or the { or then of an if, for #dump */
/* the first and last token of n's source text, its parentheses and brackets balanced; 0 when it has none */
static int node_tokens(u32 n, u32 *lo_out, u32 *hi_out) {
	u32 lo = NONE, hi = NONE;
	span_of(n, &lo, &hi);
	if (lo == NONE) return 0;
	u32 start = run_start(lo), end = run_end(hi);
	int depth = 0, unopened = 0;
	for (u32 t = lo; t <= hi; t++) {
		if (tk_open(t)) depth++;
		else if (tk_close(t)) { if (depth) depth--; else unopened++; }
	}
	while (unopened && lo > start) { lo--; if (tk_close(lo)) unopened++; else if (tk_open(lo)) unopened--; }
	/* a call without arguments has no token inside its parentheses */
	u32 cn = NK(n) == N_EXPRSTMT ? NA(n) : n;
	if (!depth && (NK(cn) == N_CALL || NK(cn) == N_DOTCALL) && hi + 1 < end && toks.v[hi + 1].kind == T_LPAREN) { hi++; depth++; }
	while (depth && hi + 1 < end) { hi++; if (tk_open(hi)) depth++; else if (tk_close(hi)) depth--; }
	*lo_out = lo; *hi_out = hi;
	return 1;
}
static StrId node_text(u32 n, int whole) {
	u32 lo, hi;
	if (!node_tokens(n, &lo, &hi)) return NONE;
	Module *m = &mods.v[toks.v[lo].mod];
	u32 end = run_end(hi);
	if (whole) {
		int depth = tk_open(lo) || toks.v[lo].kind == T_LBRACE;
		for (hi = lo; hi + 1 < end; hi++) {
			u32 t = hi + 1;
			int k = toks.v[t].kind;
			/* #dump's: in an if, a while, a set */
			if (whole == 2 && !depth &&
					(k == T_LBRACE || k == T_THEN || k == T_ELSE || k == T_EQ || k == T_PLUSEQ || k == T_MINUSEQ || k == T_STAREQ || k == T_SLASHEQ))
				break;
			if (tk_open(t) || k == T_LBRACE) depth++;
			else if (tk_close(t) || k == T_RBRACE) { if (!depth) break; depth--; }
			else if (!depth && (k == T_COMMA || k == T_NL)) break;
		}
	}
	u32 a = toks.v[lo].off, b = toks.v[hi].off + tok_len(hi);
	if (b <= a || b > m->src_len) return NONE;
	/* a condition over several lines reads as one: a line break and the indent after it are one space */
	char small[256], *buf = b - a < sizeof small ? small : xrealloc(NULL, b - a);
	u32 k = 0;
	for (u32 i = a; i < b; i++) {
		char ch = m->src[i];
		if (ch == '\n' || ch == '\r') {
			while (k && (buf[k - 1] == ' ' || buf[k - 1] == '\t')) k--;
			while (i + 1 < b && (m->src[i + 1] == ' ' || m->src[i + 1] == '\t' || m->src[i + 1] == '\n' || m->src[i + 1] == '\r')) i++;
			if (k && buf[k - 1] != '(' && buf[k - 1] != '[') buf[k++] = ' ';
			continue;
		}
		buf[k++] = ch;
	}
	if (k && buf[k - 1] == ' ') k--;
	StrId r = intern(buf, k);
	if (buf != small) free(buf);
	return r;
}

static int is_cmp_op(int op) { return op == T_EQEQ || op == T_NE || op == T_LT || op == T_LE || op == T_GT || op == T_GE; }
static int is_oprewrite(u32 n) { return NK(n) == N_DOTCALL && (node_cfl[n] & C_USERIDX); }
/* the int(op::cmp(a, b)) the checker wrote for a < b: its token is not source */
static int is_cmp_rewrite(u32 n) { return NK(n) == N_CAST && toks.v[NT(n)].pad && is_oprewrite(NB(n)); }
static void acap_add(ACaps *c, u32 n, u32 cond) {
	if (n == NONE || n == c->root || c->n == ACAP_MAX) return;
	switch (NK(n)) {
	case N_NONE: case N_INT: case N_FLOAT: case N_STR: case N_EMBED: case N_CHAR: case N_BOOL: case N_BLOCKEXPR: case N_TYPEREF: return;
	case N_ORELSE: if (extra.v[NB(n)] != ORELSE_EXPR) return; break;
	}
	if ((node_cfl[n] & C_FOLD) && NK(n) != N_IDENT && NK(n) != N_QUAL) return;
	for (u32 i = 0; i < c->n; i++) if (c->v[i].node == n) return;
	c->v[c->n++] = (ACap){n, NONE, cond, NONE};
}
/* the operands of each comparison, seen through and, or and not */
static void acap_sides(ACaps *c, u32 n, u32 cond) {
	if (NK(n) == N_BIN && (NX(n) == T_AND || NX(n) == T_OR)) { acap_sides(c, NA(n), cond); acap_sides(c, NB(n), 1); return; }
	if (NK(n) == N_UN && NX(n) == T_NOT) { acap_sides(c, NA(n), cond); return; }
	if (NK(n) == N_BIN && is_cmp_op(NX(n))) {
		if (is_cmp_rewrite(NA(n))) n = NB(NA(n));   /* a < b on a type with op::cmp: int(op::cmp(a, b)) < 1 */
		else { acap_add(c, NA(n), cond); acap_add(c, NB(n), cond); return; }
	}
	if (is_oprewrite(n)) {   /* a == b on a type with op::eq */
		u32 rec = NB(n);
		acap_add(c, NA(n), cond);
		if (extra.v[rec]) acap_add(c, extra.v[rec + 1], cond);
	}
}
/* a name followed by fields: shown whole, not piece by piece */
static int is_path(u32 n) { while (NK(n) == N_FIELDX) n = NA(n); return NK(n) == N_IDENT || NK(n) == N_QUAL; }
static void acap_walk(ACaps *c, u32 n, u32 cond) {
	if (n == NONE) return;
	if (node_cfl[n] & C_FOLD) { acap_add(c, n, cond); return; }
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: if (!(node_cfl[n] & (C_FNADDR | C_BUILTIN))) acap_add(c, n, cond); return;
	case N_FIELDX: acap_add(c, n, cond); if (!is_path(NA(n))) acap_walk(c, NA(n), cond); return;
	case N_INDEX: acap_add(c, n, cond); acap_walk(c, NA(n), cond); acap_walk(c, NB(n), cond); return;
	case N_DEREF: acap_add(c, n, cond); if (node_cfl[n] & C_USERIDX) acap_walk(c, NA(n), cond); return;
	case N_CALL: case N_DOTCALL: {
		/* fmt calls made from "a ${x}" and the checker's operator calls show their pieces only */
		if (!(NK(n) == N_CALL && NX(n) == CALL_ISTR) && !is_oprewrite(n) && !(node_cfl[n] & C_FNCALL)) acap_add(c, n, cond);
		if (NK(n) == N_DOTCALL) acap_walk(c, NA(n), cond);
		u32 rec = NB(n), na = extra.v[rec];
		for (u32 i = 0; i < na; i++) acap_walk(c, extra.v[rec + 1 + i], cond);
		return;
	}
	case N_BIN: acap_walk(c, NA(n), cond); acap_walk(c, NB(n), cond || NX(n) == T_AND || NX(n) == T_OR); return;
	case N_UN: case N_NAMED: case N_UNSAFE: case N_ORELSE: acap_walk(c, NA(n), cond); return;
	case N_CAST: case N_IS: acap_walk(c, NB(n), cond); return;
	case N_MARK: if (!(NX(n) & MARK_OWN)) acap_walk(c, NA(n), cond); return;   /* a moved value is gone */
	case N_ADDR: if (!(NF(n) & F_MUT)) acap_walk(c, NA(n), cond); return;     /* and a lent one may change */
	}
}
/* fmt_decl_for without its errors: NONE when t does not print */
static u32 fmt_probe(TypeId t, u32 tok) {
	int k = TK(t);
	if (k == TY_BAD || k == TY_NOTHING || k == TY_NEVER || k == TY_NONE_LIT || k == TY_BLOCK || k == TY_TPARAM) return NONE;
	if (n_errors > MAX_ERRORS - 10) return NONE;   /* a quiet probe must not reach the limit */
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0;
	u32 op = fmt_decl_for(t, tok);
	if (n_errors != ne) op = NONE;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	return op;
}
/* assert(cond) and assert(cond, msg): store_args, then the record; store_args itself stays with its one caller */
static u32 *assert_record(u32 cond, int whole);
static NOINLINE TypeId check_assert(u32 n, const u32 *args, u32 nargs) {
	check_value(args[0], TYPE_BOOL, MV_BORROW);
	if (nargs == 2) check_text_arg(args[1]);
	u32 *rec = assert_record(args[0], 1);
	node_aux[n] = extra.n;
	vpush(extra, nargs);
	for (u32 i = 0; i < nargs; i++) vpush(extra, args[i]);
	for (u32 i = 0; i < 2 + 4 * rec[1]; i++) vpush(extra, rec[i]);
	free(rec);
	return set_type(n, TYPE_NOTHING);
}

/* ---- #dump ---- */

/* #dump shows what a pointer points at: the root's core::fmt and deref flag, and each pointer part's
   core::fmt is its target's, with 2 set in its conditional word */
static void dump_ops(TypeId t, u32 tok, u32 *rec, u32 *op, u32 *deref) {
	*deref = 0;
	*op = fmt_probe(t, tok);
	if (TK(t) == TY_PTR) {
		u32 o = fmt_probe(types.v[t].a, tok);
		if (o != NONE) { *op = o; *deref = 1; }
	}
	for (u32 i = 0; i < rec[1]; i++) {
		u32 *pt = &rec[2 + 4 * i];
		TypeId ty = node_type[pt[0]];
		if (TK(ty) != TY_PTR) continue;
		u32 o = fmt_probe(types.v[ty].a, tok);
		if (o != NONE) { pt[1] = o; pt[2] |= 2; }
	}
}
/* #dump e has the value of e and checks e as its place would: the expected type and the move mode
   of the check_value that reached it (dump_ctx), or, as a statement, a borrow with no value */
static u32 dump_ctx_node = NONE, dump_stmt_node = NONE; static TypeId dump_ctx_exp; static int dump_ctx_mv;
static int is_dump(u32 n) { return NK(n) == N_CALL && (node_cfl[n] & C_BUILTIN) && node_ref[n] == BI_DUMP; }
/* #dump e: [1, e, the core::fmt of e or NONE, deref, then the record of assert_record] */
static NOINLINE TypeId check_dump(u32 n, const u32 *args, u32 nargs, TypeId exp) {
	if (nargs != 1) { error_at(NT(n), "write #dump followed by an expression"); return set_type(n, TYPE_NOTHING); }
	int stmt = dump_stmt_node == n;
	int ctx = dump_ctx_node == n;
	TypeId t = check_value(args[0], ctx ? dump_ctx_exp : exp, ctx ? dump_ctx_mv : MV_BORROW);
	u32 *rec = assert_record(args[0], 2), op, deref;
	dump_ops(t, NT(args[0]), rec, &op, &deref);
	if (op == NONE && !rec[1] && TK(t) != TY_BAD) error_at(NT(n), "#dump: %s does not print", type_str(t));
	node_aux[n] = extra.n;
	vpush(extra, 1);
	vpush(extra, args[0]);
	vpush(extra, op);
	vpush(extra, deref);
	for (u32 i = 0; i < 2 + 4 * rec[1]; i++) vpush(extra, rec[i]);
	free(rec);
	return set_type(n, stmt ? TYPE_NOTHING : t);
}
VecU32 dump_recs;
/* a place #dump flagged: its record, made again when it is checked again */
static COLD void dump_flagged(u32 n, TypeId t) {
	u32 *rec = assert_record(n, 2), op, deref;
	dump_ops(t, NT(n), rec, &op, &deref);
	if (op == NONE && !rec[1] && TK(t) != TY_BAD) error_at(NT(n), "#dump: %s does not print", type_str(t));
	u32 at = extra.n;
	vpush(extra, op);
	vpush(extra, deref);
	for (u32 i = 0; i < 2 + 4 * rec[1]; i++) vpush(extra, rec[i]);
	free(rec);
	for (u32 i = 0; i < dump_recs.n; i += 2) if (dump_recs.v[i] == n) { dump_recs.v[i + 1] = at; return; }
	vpush(dump_recs, n); vpush(dump_recs, at);
}
/* the record that follows the assert's arguments, built before them, pushed after */
static COLD u32 *assert_record(u32 cond, int whole) {
	print_init();
	ACaps *c = xcalloc(sizeof *c);
	c->root = cond;
	acap_sides(c, cond, 0);
	acap_walk(c, cond, 0);
	StrId ctext = node_text(cond, whole);
	u32 *r = xrealloc(NULL, (2 + 4 * c->n) * sizeof *r), k = 0;
	r[0] = ctext;
	for (u32 i = 0; i < c->n && pr_writer_type != NONE; i++) {
		ACap a = c->v[i];
		a.text = node_text(a.node, 0);
		if (a.text == NONE || a.text == ctext) continue;
		int dup = 0;
		for (u32 j = 0; j < k; j++) if (r[2 + 4 * j + 3] == a.text) dup = 1;
		if (dup) continue;
		a.op = fmt_probe(node_type[a.node], NT(a.node));
		if (a.op == NONE) continue;
		node_cfl[a.node] |= C_CAPTURE;
		r[2 + 4 * k] = a.node; r[2 + 4 * k + 1] = a.op; r[2 + 4 * k + 2] = a.cond; r[2 + 4 * k + 3] = a.text;
		k++;
	}
	r[1] = k;
	free(c);
	return r;
}

/* ---- check_builtin: the arguments and the result of each builtin ---- */

static TypeId float_arg(u32 a, TypeId exp) {
	TypeId t = check_value(a, lit_target(exp) != NONE && type_is_float(lit_target(exp)) ? lit_target(exp) : (is_lit(a) ? TYPE_F64 : NONE), MV_BORROW);
	if (type_is_int(t)) { coerce(a, t, TYPE_F64, NT(a)); return TYPE_F64; }
	if (!type_is_float(t) && TK(t) != TY_BAD) error_at(NT(a), "expected a float, found %s", type_str(t));
	return t;
}

static int argc_is_(u32 n, u32 want, const char *name, u32 *call_args, u32 call_nargs) {
	if (call_nargs != want) {
		error_at(NT(n), "%s takes %u argument%s", name, want, want == 1 ? "" : "s");
		for (u32 i = 0; i < call_nargs; i++) check_expr(call_args[i], NONE);
		return 0;
	}
	return 1;
}

#define argc_is(n, w, nm) argc_is_(n, w, nm, A, cn)
/* push(xs, x) and the other fixed-capacity forms: the allocator goes right after the container now */
#define old_fixed_form(n, nm, rest) old_fixed_form_of(n, nm, rest, "Array or String")
#define old_fixed_form_of(n, nm, rest, what) do { \
	const char *recv_ = arg_text(A[0]), *mark_ = NF(A[0]) & F_UNSAFEFN ? "#unsafe " : ""; \
	error_at(NT(n), \
		"%s grows a full %s through an allocator: write %smut %s.%s(mut allocator, %s); %smut %s.try_%s(%s) never allocates " \
		"and gives false when full", nm, what, mark_, recv_, nm, rest, mark_, recv_, nm, rest); \
	check_container_arg(A[0], 1, nm); for (u32 i_ = 1; i_ < cn; i_++) check_expr(A[i_], NONE); \
} while (0)
static void check_allocator_arg(u32 n, const char *name) {
	TypeId t = allocator_type();
	if (t != NONE) check_ptr_arg(n, type_ptr(t, 1), name, 0);
	else error_at(NT(n), "allocator type is unavailable: import std/mem");
}

/* what sort's signature cannot say: its elements have an order. Own elements are out by the []mut T itself */
/* the op::cmp(a: T, b: T) -> Ordering that orders values of t, as a < b finds it, or NONE: one gen can call as it is */
static u32 order_fn(TypeId t) {
	u32 d = op_overloadable(t) ? value_impl(H_CMP, t) : NONE;
	if (d == NONE || (decls.v[d].flags & (DF_INLINE | DF_GENERIC))) return NONE;
	Sig *s = &sigs.v[decls.v[d].aux];
	return s->np == 2 && s->ret == ordering_type && sparams.v[s->pstart].type == sparams.v[s->pstart + 1].type ? d : NONE;
}

static void sort_rules(int bi, u32 n, TypeId et) {
	if (TK(et) != TY_BAD && type_is_nocopy(et)) { error_at(NT(n), "cannot sort %s: it cannot be copied or moved", type_str(et)); return; }
	if (bi != BI_SORT || type_is_num(et) || TK(et) == TY_STR || TK(et) == TY_BAD) return;
	/* a struct or enum sorts by its op::cmp, as a < b compares by it; gen finds the decl in sort_cmps */
	u32 d = order_fn(et);
	if (d != NONE && sparams.v[sigs.v[decls.v[d].aux].pstart].type == et) { vpush(sort_cmps, n); vpush(sort_cmps, d); mark_fn_used(d); }
	else error_at(NT(n),
		"sort orders numbers, Str and types with an op::cmp, not %s: add #impl(op::cmp) fn compare(a: %s, b: %s) -> Ordering, or mut arr.sort_by({ a, b => ... })",
		type_str(et), type_str(et), type_str(et));
}

/* A Map compares a key part that has an op::eq through it, and hashes it through its op::hash: equal keys must hash
   the same, so the one needs the other. The parts are found for the key type of each Map made, key_ops keeps them */
static int key_op_ok(u32 d, TypeId t, int eq) {
	if (decls.v[d].flags & (DF_INLINE | DF_GENERIC)) return 0;
	Sig *s = &sigs.v[decls.v[d].aux];
	if (eq) return s->np == 2 && s->ret == TYPE_BOOL && sparams.v[s->pstart].type == t && sparams.v[s->pstart + 1].type == t;
	return s->np == 1 && s->ret == TYPE_U64 && sparams.v[s->pstart].type == t;
}
static void map_key_ops(TypeId t, u32 tok, int depth) {
	Type *ty = &types.v[t];
	if (depth > 64) return;   /* a type that holds itself by value: its layout reports that */
	if ((ty->kind == TY_STRUCT && !(ty->flags & TF_VARIANT)) || ty->kind == TY_ENUM) {
		u32 eq = value_impl(H_EQ, t), hash = value_impl(H_HASH, t);
		if (eq != NONE || hash != NONE) {
			const char *ts = type_str(t);
			if (eq == NONE) error_at(tok, "%s has an op::hash but no #impl(op::eq): a Map that hashes keys by op::hash compares them by op::eq", ts);
			else if (hash == NONE) error_at(tok, "%s has an op::eq, so a Map needs #impl(op::hash) too: equal keys must hash the same", ts);
			else if (!key_op_ok(eq, t, 1)) error_at(tok, "a Map compares %s keys by #impl(op::eq) fn equals(a: %s, b: %s) -> bool", ts, ts, ts);
			else if (!key_op_ok(hash, t, 0)) error_at(tok, "a Map hashes %s keys by #impl(op::hash) fn hash(x: %s) -> u64", ts, ts);
			else {
				u32 k = 0;
				while (k < key_ops.n && key_ops.v[k] != t) k += 3;
				if (k == key_ops.n) { vpush(key_ops, t); vpush(key_ops, eq); vpush(key_ops, hash); }
				mark_fn_used(eq); mark_fn_used(hash);
			}
			return;
		}
	}
	switch (TK(t)) {
	case TY_OPT: case TY_FIXED: map_key_ops(types.v[t].a, tok, depth + 1); break;
	case TY_RESULT: map_key_ops(types.v[t].a, tok, depth + 1); map_key_ops(types.v[t].b, tok, depth + 1); break;
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < types.v[t].count; i++) map_key_ops(tfields.v[types.v[t].fields + i].type, tok, depth + 1);
		break;
	}
}

/* min, max and clamp of values that are not numbers: in the order a < b has, the type's op::cmp or Str's own.
   A[0] is checked already and has the type ta; gen finds the op::cmp in sort_cmps */
static TypeId check_ordered(u32 n, const char *nm, u32 *A, u32 cn, TypeId ta) {
	u32 d = order_fn(ta);
	TypeId t = d != NONE ? sparams.v[sigs.v[decls.v[d].aux].pstart].type : TK(ta) == TY_STR ? ta : NONE;
	if (t == NONE || !convertible(ta, t) || type_is_own(t) || type_is_nocopy(t)) {
		TypeId whole = decay(ta);   /* Status.Warn has no order: Status has */
		if (TK(ta) == TY_BAD) {}
		else if (t != NONE && type_is_own(t)) error_at(NT(n), "%s of own values is not supported", nm);
		else if (t != NONE && type_is_nocopy(t)) error_at(NT(n), "%s of non-copyable values is not supported", nm);
		else if (op_overloadable(whole))
			error_at(NT(n), "%s orders numbers, Str and types with an op::cmp, not %s: add #impl(op::cmp) fn compare(a: %s, b: %s) -> Ordering",
				nm, type_str(whole), type_str(whole), type_str(whole));
		else error_at(NT(n), "%s orders numbers, Str and types with an op::cmp, not %s", nm, type_str(whole));
		for (u32 i = 1; i < cn; i++) check_expr(A[i], NONE);
		return TYPE_BAD;
	}
	coerce(A[0], ta, t, NT(A[0]));
	for (u32 i = 1; i < cn; i++) check_value(A[i], t, MV_BORROW);
	if (d != NONE) { vpush(sort_cmps, n); vpush(sort_cmps, d); mark_fn_used(d); }
	return t;
}

/* name = value arguments of a builtin call put in the order of its std declaration's parameters, in args. A call
   with one argument fewer than the declaration leaves out its allocator: put(m, k, v) of put(m, allocator, k, v) */
static int builtin_named_args(u32 n, int bi, u32 d, CallArgs actual) {
	u32 *args = actual.v, cn = actual.n;
	const char *nm = bi_names[bi];
	if (d == NONE && nm[0] != '#' && !strchr(nm, ':')) d = lookup_fn_for_dot(bi_ids[bi], recv_type_peek(actual.v[0]));
	if (d == NONE || decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_BUILTIN)) {
		for (u32 i = 0; i < cn; i++) if (NK(args[i]) == N_NAMED) { error_at(NT(args[i]), "%s takes positional arguments only", nm); check_args_loose(actual, 0, 0); return 0; }
		return 1;
	}
	u32 rec = NA(decls.v[d].node), np = extra.v[rec + 1];
	StrId names[33]; u32 count = 0;
	StrId skipped = cn + 1 == np ? intern_c("allocator") : NONE;
	for (u32 j = 0; j < np && count < 33; j++) {
		StrId pn = TOKSTR(NT(extra.v[extra.v[rec] + j]));
		if (pn != skipped) names[count++] = pn;
	}
	if (count != cn) return 1;   /* the builtin's own check counts the arguments */
	u32 res[33]; for (u32 i = 0; i < cn; i++) res[i] = NONE;
	u32 pos = 0; int named_seen = 0, ok = 1;
	for (u32 i = 0; i < cn; i++) {
		u32 a = args[i];
		if (NK(a) != N_NAMED) {
			if (named_seen) { error_at(NT(a), "positional arguments come before named ones"); ok = 0; continue; }
			res[pos++] = a; continue;
		}
		named_seen = 1;
		StrId pn = TOKSTR(NT(a));
		u32 j = 0;
		while (j < count && names[j] != pn) j++;
		if (j == count) { error_at(NT(a), "%s has no parameter %s", nm, str_of(pn)); ok = 0; continue; }
		if (res[j] != NONE) { error_at(NT(a), "%s passed twice", str_of(pn)); ok = 0; continue; }
		res[j] = NA(a);
	}
	for (u32 j = 0; ok && j < cn; j++) if (res[j] == NONE) { error_at(NT(n), "missing argument %s to %s", str_of(names[j]), nm); ok = 0; }
	if (!ok) { check_args_loose(actual, 0, 0); return 0; }
	memcpy(args, res, cn * sizeof *args);
	return 1;
}

/* p.trim() with p a *Str or a *String reads the receiver through the pointer, as a user function's dot-call does */
static u32 text_recv(u32 n, u32 a) {
	if (NK(n) != N_DOTCALL || NA(n) != a) return a;
	TypeId t = node_type[a];   /* finding the builtin checked the receiver */
	if (t == NONE || TK(t) != TY_PTR || (TK(types.v[t].a) != TY_STR && TK(types.v[t].a) != TY_STRING)) return a;
	u32 d = mk_node(N_DEREF, 0, 0, NT(a), a, 0);   /* mk_node may move nodes.v */
	nodes.v[n].a = d;
	return d;
}

static TypeId check_builtin(CallArgs actual, u32 n, int bi, TypeId exp, u32 decl, TypeId ctor_type) {
	if (NF(n) & F_TARGS) error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(bi_ids[bi]));
	const char *nm = bi_names[bi];
	int unsafe_here = in_unsafe;
	in_unsafe = 0;
	u32 *A;
	u32 cn = actual.n;
	if (cn > 33) { error_at(NT(n), "more than 33 arguments to %s is not supported", nm); return set_type(n, TYPE_BAD); }
	u32 local[33]; for (u32 i = 0; i < cn; i++) local[i] = actual.v[i];
	int named = 0;
	for (u32 i = 0; i < cn; i++) if (NK(local[i]) == N_NAMED) named = 1;
	if (named && !builtin_named_args(n, bi, decl, (CallArgs){local, cn})) return set_type(n, TYPE_BAD);
	u32 alloc_arg = NONE;
	if (bi == BI_WITH_CAP || bi == BI_WITH_LEN || bi == BI_CLONE || bi == BI_FMT) {
		const char *shown = nm[0] == '#' ? nm + 1 : nm;   /* the table says #with_cap */
		if ((bi == BI_WITH_CAP || bi == BI_WITH_LEN) && ctor_type == NONE) {
			error_at(NT(n), "%s is a constructor: write Array[T].%s(mut allocator, n)", shown, shown);
			for (u32 i = 0; i < cn; i++) check_expr(local[i], NONE);
			return set_type(n, TYPE_BAD);
		}
		if (cn == 0) { error_at(NT(n), "%s needs an allocator first: write %s(mut allocator, ...)", shown, shown); return set_type(n, TYPE_BAD); }
		alloc_arg = local[0]; allocator_missing = 0; cont_more = cn > 1;
		/* text has no type of its own to check here, and a String without its allocator would only say the same */
		if (NK(alloc_arg) == N_STR || (NK(alloc_arg) == N_CALL && NX(alloc_arg) == CALL_ISTR)) {
			error_at(NT(alloc_arg), "%s needs an allocator first: write %s(mut allocator, \"...\")", shown, shown);
			allocator_missing = 1;
		} else check_allocator_arg(alloc_arg, shown);
		/* the first argument was not an allocator: the rest are not shifted, one mistake gives one error */
		if (allocator_missing) {
			for (u32 i = 1; i < cn; i++) if (!(NK(local[i]) == N_CALL && NX(local[i]) == CALL_ISTR)) check_expr(local[i], NONE);
			return set_type(n, TYPE_BAD);
		}
		memmove(local, local + 1, (--cn) * sizeof *local);
	}
	u32 print_ops[33]; int printing = 0;
	if (bi == BI_PRINT || bi == BI_PRINTLN || bi == BI_EPRINTLN || bi == BI_FMT || bi == BI_PANIC) {
		/* an interpolated string among the values is spliced in: println("x = ${x}") builds no String */
		u32 flat[32], fn_ = 0; int grew = 0;
		for (u32 i = 0; i < cn; i++) {
			u32 a = local[i];
			if (NK(a) == N_CALL && NX(a) == CALL_ISTR) {
				u32 rec = NB(a), na = extra.v[rec];
				for (u32 j = 0; j < na; j++) { if (fn_ < 32) flat[fn_] = extra.v[rec + 1 + j]; fn_++; }
				grew = 1;
			} else { if (fn_ < 32) flat[fn_] = a; fn_++; }
		}
		if (grew) {
			if (fn_ > 32) {
				error_at(NT(n), "more than 32 values to %s, the pieces of its strings included, is not supported", nm); return set_type(n, TYPE_BAD);
			}
			cn = fn_; memcpy(local, flat, cn * sizeof *local);
		}
	}
	A = local;
	TypeId r = TYPE_NOTHING;
	cont_more = cn > 1;
	switch (bi) {
	case BI_TRY_PUSH:
	case BI_PUSH: {
		/* push(xs, allocator, x) grows a full container; try_push(xs, x) never allocates */
		if (bi == BI_PUSH && cn == 2) {
			old_fixed_form(n, nm, "x");
			return set_type(n, TYPE_BAD);
		}
		if (!argc_is(n, bi == BI_PUSH ? 3 : 2, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		u32 x = A[bi == BI_PUSH ? 2 : 1];
		if (bi == BI_PUSH) check_allocator_arg(A[1], nm);
		if (TK(c) == TY_ARRAY) {
			TypeId et = types.v[c].a;
			/* a full Array would drop the moved-in element: try_push only takes plain ones */
			if (bi == BI_TRY_PUSH && type_is_own(et))
				error_at(NT(n), "no try_push for %s: elements are own and a full Array would lose one, use push(mut a, mut allocator, x)", type_str(c));
			TypeId vt = check_value(x, et, type_is_own(et) ? MV_MOVE : MV_BORROW);
			check_launder(x, vt, NT(x));
			u32 dst = NONE;
			if (TK(et) == TY_THREAD) {
				u32 cnode = A[0];
				while (NK(cnode) == N_MARK || NK(cnode) == N_ADDR) cnode = NA(cnode);
				if (node_type[cnode] != NONE && TK(node_type[cnode]) == TY_ARRAY && place_on_stack(cnode)) dst = cnode;
			}
			check_stack_escape(x, vt, dst, NT(x));
		} else if (TK(c) == TY_STRING) {
			check_value(x, TYPE_U8, MV_BORROW);
		} else if (TK(c) != TY_BAD)
			error_at(NT(n), "no push for %s: push takes an Array or a String", type_str(TK(c) == TY_SLICE ? c : node_type[A[0]]));
		if (bi == BI_TRY_PUSH) r = TYPE_BOOL;
		break;
	}
	case BI_POP: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (TK(c) != TY_ARRAY) { if (TK(c) != TY_BAD) error_at(NT(n), "pop needs an Array"); r = TYPE_BAD; }
		else r = type_opt(types.v[c].a);
		break;
	}
	case BI_LEN: case BI_CAP: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 0, nm);
		int k = TK(c);
		if (k != TY_ARRAY && k != TY_STRING && k != TY_MAP && !(k == TY_STR && bi == BI_LEN) && !((k == TY_FIXED || k == TY_SLICE) && bi == BI_LEN) &&
				k != TY_BAD)
			error_at(NT(n), "%s of %s", nm, type_str(c));
		r = TYPE_INT;
		break;
	}
	case BI_CLEAR: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		int k = TK(c);
		if (k == TY_ARRAY && type_is_own(types.v[c].a)) error_at(NT(n), "no clear for %s: elements are own, use drain", type_str(c));
		else if (k == TY_MAP && type_is_own(types.v[c].b)) error_at(NT(n), "no clear for %s: values are own", type_str(c));
		else if (k != TY_ARRAY && k != TY_STRING && k != TY_MAP && k != TY_BAD) error_at(NT(n), "clear of %s", type_str(c));
		break;
	}
	case BI_GET: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 0, nm);
		int k = TK(c);
		if (k == TY_MAP) {
			check_value(A[1], types.v[c].a, MV_BORROW);
			if (type_is_own(types.v[c].b)) error_at(NT(n), "no get for %s: values are own, use get_ptr or remove", type_str(c));
			r = type_opt(types.v[c].b);
			break;
		}
		if (k != TY_ARRAY && k != TY_SLICE && k != TY_FIXED) {
			if (k != TY_BAD) error_at(NT(n), "%s needs an Array, a Slice or a [N]T, not %s", nm, type_str(c));
			check_value(A[1], TYPE_INT, MV_BORROW); r = TYPE_BAD; break;
		}
		check_value(A[1], TYPE_INT, MV_BORROW);
		TypeId et = types.v[c].a;
		if (type_is_own(et)) error_at(NT(n), "no get for %s: elements are own, use &a[i]%s", type_str(c), k == TY_ARRAY ? " or pop" : "");   /* only an Array has pop */
		else if (type_is_nocopy(et)) error_at(NT(n), "no get for %s: %s cannot be copied, use &a[i]", type_str(c), type_str(et));
		r = et;
		break;
	}
	case BI_SWAP_REMOVE: case BI_REMOVE_AT: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		check_value(A[1], TYPE_INT, MV_BORROW);
		if (TK(c) != TY_ARRAY) { if (TK(c) != TY_BAD) error_at(NT(n), "%s needs an Array", nm); r = TYPE_BAD; }
		else r = types.v[c].a;
		break;
	}
	case BI_TRY_INSERT_AT:
	case BI_INSERT_AT: {
		int g = bi == BI_INSERT_AT;   /* insert_at(a, allocator, i, x) grows; try_insert_at(a, i, x) never allocates */
		if (g && cn == 3) { old_fixed_form(n, nm, "i, x"); return set_type(n, TYPE_BAD); }
		if (!argc_is(n, g ? 4 : 3, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (g) check_allocator_arg(A[1], nm);
		check_value(A[g + 1], TYPE_INT, MV_BORROW);
		if (!g) r = TYPE_BOOL;
		if (TK(c) != TY_ARRAY) { if (TK(c) != TY_BAD) error_at(NT(n), "%s needs an Array", nm); break; }
		if (!g && type_is_own(types.v[c].a))
			error_at(NT(n), "no try_insert_at for %s: elements are own and a full Array would lose one, use insert_at(mut a, mut allocator, i, x)", type_str(c));
		TypeId vt = check_value(A[g + 2], types.v[c].a, type_is_own(types.v[c].a) ? MV_MOVE : MV_BORROW);
		check_launder(A[g + 2], vt, NT(A[g + 2]));
		check_stack_escape(A[g + 2], vt, NONE, NT(A[g + 2]));
		break;
	}
	case BI_TRY_RESIZE:
	case BI_RESIZE: {
		int g = bi == BI_RESIZE;   /* resize(a, allocator, n) grows; try_resize(a, n) never allocates */
		if (g && cn == 2) { old_fixed_form(n, nm, "n"); return set_type(n, TYPE_BAD); }
		if (!argc_is(n, g ? 3 : 2, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (g) check_allocator_arg(A[1], nm);
		check_value(A[g + 1], TYPE_INT, MV_BORROW);
		if (!g) r = TYPE_BOOL;
		if ((TK(c) != TY_ARRAY && TK(c) != TY_STRING) || (TK(c) == TY_ARRAY && type_is_own(types.v[c].a)))
			if (TK(c) != TY_BAD) error_at(NT(n), "resize needs an Array of plain elements or a String");
		break;
	}
	case BI_SLICE: {
		if (!argc_is(n, 3, nm)) return set_type(n, TYPE_BAD);
		/* (&mut a).slice(i, j) and (mut p).slice(i, j) give a writable view; a.slice(i, j) a read-only one */
		int wview = (NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT)) || (NK(A[0]) == N_MARK && NX(A[0]) == MARK_MUT);
		TypeId c = check_container_arg(A[0], wview, nm);
		check_value(A[1], TYPE_INT, MV_BORROW); check_value(A[2], TYPE_INT, MV_BORROW);
		int k = TK(c);
		if (k == TY_ARRAY || k == TY_FIXED || k == TY_SLICE) {
			/* a view of the elements: a Slice[T] sharing the buffer, no copy */
			if (type_is_own(types.v[c].a)) error_at(NT(n), "no slice of own elements");
			r = type_slice(types.v[c].a, wview);   /* Slice[T, mut] when marked, Slice[T] when not */
			type_seed_fields(r);
		}
		else if (k == TY_STR || k == TY_STRING) { r = TYPE_STR; if (wview && k == TY_STR) error_at(NT(n), "nothing to mutate"); }
		else { if (k != TY_BAD) error_at(NT(n), "slice of %s", type_str(c)); r = TYPE_BAD; }
		break;
	}
	case BI_LAST: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 0, nm);
		if (TK(c) != TY_ARRAY && TK(c) != TY_SLICE && TK(c) != TY_FIXED) {
			if (TK(c) != TY_BAD) error_at(NT(n), "last needs an Array, a Slice or a [N]T, not %s", type_str(c));
			r = TYPE_BAD; break;
		}
		if (type_is_own(types.v[c].a)) error_at(NT(n), "no last for own elements, use &a[i]");
		else if (type_is_nocopy(types.v[c].a)) error_at(NT(n), "no last for %s: %s cannot be copied, use &a[i]", type_str(c), type_str(types.v[c].a));
		r = type_opt(types.v[c].a);
		break;
	}
	case BI_CONSUME: case BI_DRAIN: {
		error_at(NT(n), "%s hands out each element: write for x in %s(...) { ... }", nm, nm);
		for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
		r = TYPE_BAD; break;
	}
	case BI_TRY_PUT:
	case BI_FETCH_PUT:
	case BI_PUT: {
		/* put and fetch_put(m, allocator, k, v) grow a full Map; try_put(m, k, v) never allocates */
		if (bi == BI_PUT && cn == 3) { old_fixed_form_of(n, nm, "key, val", "Map"); return set_type(n, TYPE_BAD); }
		if (bi == BI_FETCH_PUT && cn == 3) {
			error_at(NT(n), "fetch_put grows a full Map through an allocator: write mut %s.fetch_put(mut allocator, key, val)", arg_text(A[0]));
			check_container_arg(A[0], 1, nm);
			for (u32 i = 1; i < cn; i++) check_expr(A[i], NONE);
			return set_type(n, TYPE_BAD);
		}
		int grows = bi != BI_TRY_PUT;
		if (!argc_is(n, grows ? 4 : 3, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		u32 key = A[grows ? 2 : 1], val = A[grows ? 3 : 2];
		if (grows) check_allocator_arg(A[1], nm);
		if (TK(c) != TY_MAP) {
			if (TK(c) != TY_BAD) error_at(NT(n), "%s needs a Map", nm);
			check_expr(key, NONE); check_expr(val, NONE);
			r = TYPE_BAD; break;
		}
		/* try_put gives only a bool: a full Map, or the old value under the key, would be lost */
		if (!grows && type_is_own(types.v[c].b))
			error_at(NT(n), "no try_put for %s: values are own and a full Map or a replaced value would be lost, use fetch_put(mut m, mut allocator, k, v)", type_str(c));
		if (bi == BI_PUT && type_is_own(types.v[c].b))
			error_at(NT(n), "no put for %s: values are own and a replaced value would be lost, use fetch_put(mut m, mut allocator, k, v)", type_str(c));
		TypeId kt = check_value(key, types.v[c].a, MV_BORROW);
		TypeId vt = check_value(val, types.v[c].b, type_is_own(types.v[c].b) ? MV_MOVE : MV_BORROW);
		check_launder(key, kt, NT(key));
		check_launder(val, vt, NT(val));
		check_stack_escape(key, types.v[c].a, NONE, NT(key));
		check_stack_escape(val, vt, NONE, NT(val));
		r = bi == BI_TRY_PUT ? TYPE_BOOL : bi == BI_PUT ? TYPE_NOTHING : type_opt(types.v[c].b);
		break;
	}
	case BI_HAS: case BI_REMOVE: case BI_GET_PTR: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		u32 lends = lends_elements;
		if (bi == BI_GET_PTR) lends_elements = A[0];
		TypeId c = check_container_arg(A[0], bi != BI_HAS, nm);
		lends_elements = lends;
		if (TK(c) != TY_MAP) { if (TK(c) != TY_BAD) error_at(NT(n), "%s needs a Map", nm); check_expr(A[1], NONE); r = TYPE_BAD; break; }
		check_value(A[1], types.v[c].a, MV_BORROW);
		r = bi == BI_HAS ? TYPE_BOOL : bi == BI_REMOVE ? type_opt(types.v[c].b) : type_opt(type_ptr(types.v[c].b, 1));
		break;
	}
	case BI_EQUAL: case BI_STARTS_WITH: case BI_ENDS_WITH: case BI_INDEX_OF: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		A[0] = text_recv(n, A[0]);
		for (int i = 0; i < 2; i++) {
			TypeId t = check_value(A[i], NONE, MV_BORROW);
			if (TK(t) == TY_STRING) coerce(A[i], t, TYPE_STR, NT(A[i]));
			/* gen reads a Str through the pointer: a String starts with the same two words */
			else if (TK(t) == TY_PTR && (TK(types.v[t].a) == TY_STR || TK(types.v[t].a) == TY_STRING)) {}
			else if (TK(t) != TY_STR && TK(t) != TY_BAD) error_at(NT(A[i]), "%s needs Str arguments, not %s", nm, type_str(t));
		}
		r = bi == BI_INDEX_OF ? type_opt(TYPE_INT) : TYPE_BOOL;
		break;
	}
	case BI_TRY_PUSH_STR:
	case BI_PUSH_STR: {
		int g = bi == BI_PUSH_STR;   /* push_str(s, allocator, text) grows; try_push_str(s, text) never allocates */
		if (g && cn == 2) { old_fixed_form(n, nm, "text"); return set_type(n, TYPE_BAD); }
		if (!argc_is(n, g ? 3 : 2, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (g) check_allocator_arg(A[1], nm);
		if (TK(c) != TY_STRING && TK(c) != TY_BAD) error_at(NT(n), "%s needs a String", nm);
		check_value(A[g + 1], TYPE_STR, MV_BORROW);
		if (!g) r = TYPE_BOOL;
		break;
	}
	case BI_WRITE: {
		/* write(mut w, x): x printed into the Writer, as println would print it */
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		print_init();
		if (pr_writer_type != NONE) check_ptr_arg(A[0], type_ptr(pr_writer_type, 1), nm, 0);
		print_ops[0] = NONE;
		check_print_args(A + 1, 1, print_ops + 1); printing = 1;
		break;
	}
	case BI_AS_STR: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 0, nm);
		if (!((TK(c) == TY_ARRAY || TK(c) == TY_SLICE || TK(c) == TY_FIXED) && types.v[c].a == TYPE_U8) &&
				TK(c) != TY_STRING && TK(c) != TY_BAD)
			error_at(NT(n), "as_str needs an Array[u8], a [N]u8, a Slice[u8] or a String");
		r = TYPE_STR; break;
	}
	case BI_STR_AS_BYTES: {
		/* the bytes as a read-only Slice[u8] sharing them: the same two words, so gen copies nothing */
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		A[0] = text_recv(n, A[0]);
		check_value(A[0], TYPE_STR, MV_BORROW);
		r = type_slice(TYPE_U8, 0);
		type_seed_fields(r);
		break;
	}
	case BI_PARSE_INT: case BI_PARSE_FLOAT: case BI_TRIM: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		A[0] = text_recv(n, A[0]);
		check_value(A[0], TYPE_STR, MV_BORROW);
		r = bi == BI_PARSE_INT ? type_opt(TYPE_INT) : bi == BI_PARSE_FLOAT ? type_opt(TYPE_F64) : TYPE_STR;
		break;
	}
	case BI_PRINT: case BI_PRINTLN: case BI_EPRINTLN: check_print_args(A, cn, print_ops); printing = 1; r = TYPE_NOTHING; break;
	case BI_FMT: check_print_args(A, cn, print_ops); printing = 1; r = TYPE_STRING; break;
	case BI_PANIC:
		if (cn == 0) error_at(NT(n), "panic needs a message");
		else { check_print_args(A, cn, print_ops); printing = 1; }
		r = TYPE_NEVER;
		break;
	case BI_ASSERT:
		if (cn < 1 || cn > 2) { error_at(NT(n), "assert(cond) or assert(cond, msg)"); break; }
		return check_assert(n, A, cn);
	case BI_DUMP: return check_dump(n, A, cn, exp);
	case BI_DEBUGGER: r = TYPE_NOTHING; break;
	case BI_CLONE: {
		if (cn != 1) {
			error_at(NT(n), "clone takes an allocator and a value: write clone(mut allocator, x)");
			for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
			return set_type(n, TYPE_BAD);
		}
		TypeId t = check_expr(A[0], NONE);
		if (reach && type_is_own(t) && !is_place(A[0]) && NK(A[0]) != N_MARK) error_at(NT(A[0]), "result not consumed");
		if (type_is_own(t)) error_at(NT(n), "cannot clone %s: it is own", type_str(t));
		else if (type_is_nocopy(t)) error_at(NT(n), "cannot clone %s: it cannot be copied", type_str(t));
		else if ((types.v[t].flags & TF_HAS_MUT) && TK(t) != TY_SLICE) error_at(NT(n), "cannot clone %s: it holds a *mut", type_str(t));
		r = t; if (TK(t) == TY_STRING) r = TYPE_STRING;
		if (TK(t) == TY_SLICE || TK(t) == TY_FIXED) r = type_array(types.v[t].a);   /* a copy of a view is an Array of its own */
		break;
	}
	case BI_FORGET: {
		if (!unsafe_here) error_at(NT(n), "forget ends a value without checks, write #unsafe forget(own x)");
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		check_value(A[0], NONE, MV_MOVE);
		break;
	}
	case BI_SOME: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId inner = exp != NONE && TK(exp) == TY_OPT ? types.v[exp].a : NONE;
		TypeId t = check_value(A[0], inner, inner != NONE && type_is_own(inner) ? MV_MOVE : MV_MOVE);
		/* with nothing expected, some(Verb.Any) is a ?Verb, as let d = Verb.Any is a Verb */
		if (inner == NONE) { inner = decay(t); if (inner != t) coerce(A[0], t, inner, NT(A[0])); }
		r = type_opt(inner);
		break;
	}
	case BI_REPLACE: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		if (!(NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT))) error_at(NT(A[0]), "replace takes the place as &mut place");
		TypeId pt = check_expr(A[0], NONE);
		TypeId t = TK(pt) == TY_PTR ? types.v[pt].a : TYPE_BAD;
		if (TK(t) != TY_BAD && type_is_nocopy(t))
			error_at(NT(n), "cannot replace %s: it cannot be copied or moved", type_str(t));
		TypeId vt = check_value(A[1], t, MV_MOVE);
		/* a store into the place, as set is */
		if (NK(A[0]) == N_ADDR && TK(t) != TY_BAD) { check_launder(A[1], vt, NT(A[1])); check_stack_escape(A[1], vt, NA(A[0]), NT(A[1])); }
		r = t; break;
	}
	case BI_TAKE_VALUE: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		if (!(NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT))) error_at(NT(A[0]), "take_value takes the place as &mut place");
		TypeId pt = check_expr(A[0], NONE);
		TypeId t = TK(pt) == TY_PTR ? types.v[pt].a : TYPE_BAD;
		if (TK(t) != TY_OPT && TK(t) != TY_BAD) error_at(NT(n), "take_value needs an optional place, not %s", type_str(t));
		else if (TK(t) == TY_OPT && type_is_nocopy(t))
			error_at(NT(n), "cannot take_value on %s: %s cannot be copied or moved", type_str(t), type_str(types.v[t].a));
		r = t; break;
	}
	case BI_ENSURE_CAP: {
		if (!argc_is(n, 3, nm)) return set_type(n, TYPE_BAD);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (TK(c) != TY_ARRAY && TK(c) != TY_STRING && TK(c) != TY_MAP && TK(c) != TY_BAD)
			error_at(NT(n), "ensure_cap takes an Array, String or Map");
		check_allocator_arg(A[1], nm); check_value(A[2], TYPE_INT, MV_BORROW); break;
	}
	case BI_WITH_CAP: case BI_WITH_LEN: {
		const char *cn_ = nm + 1;   /* the table says #with_cap */
		if (cn != 1) {
			error_at(NT(n), "%s takes an allocator and a size: write %s(mut allocator, n)", cn_, cn_);
			for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
			return set_type(n, TYPE_BAD);
		}
		if (bi == BI_WITH_LEN && TK(ctor_type) == TY_ARRAY && type_is_own(types.v[ctor_type].a))
			error_at(NT(n), "with_len fills with zero values; own elements must be pushed");
		check_value(A[0], TYPE_INT, MV_BORROW);
		if (bi == BI_WITH_CAP && TK(ctor_type) == TY_MAP) map_key_ops(types.v[ctor_type].a, NT(n), 0);
		r = ctor_type; break;
	}
	case BI_MEM_AT: case BI_MEM_WRITE: {
		if (!unsafe_here) { error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", nm, nm); }
		if (bi == BI_MEM_AT) {
			/* the address of element i from p, in elements, as writable as the mark: mem::at(mut p, i) is a *mut T, mem::at(p, i) a *T */
			if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
			u32 a0 = A[0]; int wm = NK(a0) == N_MARK && NX(a0) == MARK_MUT;
			TypeId pt = check_value(wm ? NA(a0) : a0, NONE, MV_BORROW);
			if (wm) set_type(a0, pt);
			check_value(A[1], TYPE_INT, MV_BORROW);
			if (TK(pt) == TY_PTR) {
				type_layout(types.v[pt].a, NT(n));
				if (wm && !types.v[pt].b) { error_at(NT(a0), "%s is read-only: mut needs a *mut pointer", type_str(pt)); r = TYPE_BAD; }
				else r = type_ptr(types.v[pt].a, wm || (NK(a0) == N_ADDR && (NF(a0) & F_MUT)));
			}
			else { if (TK(pt) != TY_BAD) error_at(NT(A[0]), "mem::at takes a pointer, not %s", type_str(pt)); r = TYPE_BAD; }
		} else {
			/* x moves into the memory at p; what was there is neither read nor ended */
			if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
			TypeId pt = check_value(A[0], NONE, MV_BORROW);
			if (TK(pt) != TY_PTR || !types.v[pt].b) {
				if (TK(pt) != TY_BAD) error_at(NT(A[0]), "mem::write takes a *mut T, not %s", type_str(pt));
				check_expr(A[1], NONE);
				break;
			}
			TypeId et = types.v[pt].a;
			TypeId vt = check_value(A[1], et, type_is_own(et) ? MV_MOVE : MV_BORROW);
			check_launder(A[1], vt, NT(A[1]));
			check_stack_escape(A[1], vt, NONE, NT(A[1]));
		}
		break;
	}
	case BI_BUILD_FLAG: {
		/* a constant; the name is a literal, so every flag the program asks for is known */
		if (!argc_is(n, 1, "build::flag")) return set_type(n, TYPE_BAD);
		check_value(A[0], TYPE_STR, MV_BORROW);
		if (NK(A[0]) != N_STR) error_at(NT(A[0]), "build::flag takes a string literal, the name given to --flag");
		else {
			StrId f = NA(A[0]);
			u32 k = 0;
			while (k < build_flags_asked.n && build_flags_asked.v[k] != f) k++;
			if (k == build_flags_asked.n) vpush(build_flags_asked, f);
		}
		r = TYPE_BOOL;
		break;
	}
	case BI_MOVE_OUT: {
		/* the T at p, moved out bit for bit: a fresh owned value. p is left as it was. */
		if (!unsafe_here) error_at(NT(n), "mem::move_out moves a value out without checks, write #unsafe mem::move_out(p)");
		if (!argc_is(n, 1, "mem::move_out")) return set_type(n, TYPE_BAD);
		TypeId pt = check_value(A[0], NONE, MV_BORROW);
		if (TK(pt) == TY_PTR && types.v[pt].b) r = types.v[pt].a;
		else { if (TK(pt) != TY_BAD) error_at(NT(A[0]), "mem::move_out takes a *mut T, not %s", type_str(pt)); r = TYPE_BAD; }
		break;
	}
	case BI_WRAPPING_ADD: case BI_WRAPPING_SUB: case BI_WRAPPING_MUL: {
		/* arithmetic that wraps on purpose, in every build */
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		r = check_pair(A[0], NONE, A[1], exp, NT(n));
		if (!type_is_int(r) && TK(r) != TY_BAD) error_at(NT(n), "%s needs integers, not %s", nm, type_str(r));
		break;
	}
	case BI_POPCOUNT: case BI_CTZ: case BI_CLZ: {
		/* bit counts of an integer, as an int; ctz and clz of 0 are its width */
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		TypeId t = check_value(A[0], NONE, MV_BORROW);
		if (!type_is_int(t) && TK(t) != TY_BAD) error_at(NT(n), "%s needs an integer, not %s", nm, type_str(t));
		r = TYPE_INT;
		break;
	}
	case BI_MIN: case BI_MAX: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		TypeId ta = is_untyped(A[0]) ? NONE : check_operand(A[0], lit_target(exp));
		if (ta != NONE && !type_is_num(ta)) { r = check_ordered(n, nm, A, cn, ta); break; }
		r = check_pair(A[0], ta, A[1], exp, NT(n));
		break;
	}
	case BI_ABS: {
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		r = check_value(A[0], lit_target(exp), MV_BORROW);
		if (!type_is_num(r) && TK(r) != TY_BAD) error_at(NT(n), "abs needs a number");
		break;
	}
	case BI_CLAMP: {
		if (!argc_is(n, 3, nm)) return set_type(n, TYPE_BAD);
		TypeId t = check_value(A[0], lit_target(exp), MV_BORROW);
		if (!type_is_num(t)) { r = check_ordered(n, nm, A, cn, t); break; }
		check_value(A[1], t, MV_BORROW); check_value(A[2], t, MV_BORROW);
		r = t;
		break;
	}
	case BI_SQRT: case BI_SIN: case BI_COS: case BI_TAN: case BI_FLOOR: case BI_CEIL: case BI_ROUND: case BI_EXP: case BI_LOG:
	case BI_ASIN: case BI_ACOS: case BI_ATAN: case BI_LOG2:
		if (!argc_is(n, 1, nm)) return set_type(n, TYPE_BAD);
		r = float_arg(A[0], exp);
		break;
	case BI_ATAN2: case BI_POW: case BI_HYPOT: case BI_FMOD: {
		if (!argc_is(n, 2, nm)) return set_type(n, TYPE_BAD);
		/* an untyped argument takes the other one's type, as an operand does: pow(x, 0.5) */
		TypeId a, b;
		if (is_untyped(A[0]) && !is_untyped(A[1])) { b = float_arg(A[1], exp); a = float_arg(A[0], b); }
		else { a = float_arg(A[0], exp); b = float_arg(A[1], is_untyped(A[1]) && !is_untyped(A[0]) ? a : exp); }
		r = arith_unify(A[0], a, A[1], b, NT(n));
		break;
	}
	case BI_THREAD_SPAWN: {
		check_alloc_effect(n, 1, "spawn");
		/* thread::spawn(f, arg): f is a *fn of one parameter, a name or any value; arg is checked as
		   the argument of a call through it, with its marks */
		if (!argc_is(n, 2, "spawn")) return set_type(n, TYPE_BAD);
		TypeId ft = check_value(A[0], NONE, MV_BORROW);
		Type *t = &types.v[ft];
		if (t->kind == TY_FNPTR && (t->flags & TF_ALLOC)) error_at(NT(A[0]), "spawn requires a plain *fn: a worker cannot grow memories");
		else if (t->kind == TY_FNPTR && (t->flags & TF_UNSAFE)) {
			error_at(NT(A[0]), "spawn requires a plain *fn: an #unsafe fn cannot start a thread");
			check_expr(A[1], NONE); r = TYPE_BAD; break;
		}
		if (t->kind != TY_FNPTR || t->count != 1) {
			if (t->kind == TY_FNPTR) error_at(NT(A[0]), "spawn passes one argument, the function takes %u", t->count);
			else if (t->kind != TY_BAD) error_at(NT(A[0]), "spawn runs a *fn with one parameter, not %s", type_str(ft));
			check_expr(A[1], NONE); r = TYPE_BAD; break;
		}
		check_fnptr_arg(A[1], tfields.v[t->fields]);
		u32 k; for (k = 0; k < spawn_types.n && spawn_types.v[k] != ft; k++) {}
		if (k == spawn_types.n) vpush(spawn_types, ft);
		r = type_thread(types.v[ft].b);
		break;
	}
	case BI_EACH: case BI_EACH_INDEXED: case BI_RANGE: case BI_SPLIT:
		error_at(NT(n), "%s is only for for loops: for x in %s(...)", nm, nm);
		for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
		r = TYPE_BAD; break;
	default:
		error_at(NT(n), "%s cannot be called here", nm);
		r = TYPE_BAD;
	}
	if (alloc_arg != NONE) {
		if (cn >= 33) { error_at(NT(n), "too many allocation arguments"); return set_type(n, TYPE_BAD); }
		memmove(local + 1, local, cn * sizeof *local); local[0] = alloc_arg;
		if (printing) { memmove(print_ops + 1, print_ops, cn * sizeof *print_ops); print_ops[0] = 0; }
		cn++;
	}
	if (r == TYPE_NEVER) reach = 0;
	node_aux[n] = extra.n;
	vpush(extra, cn);
	for (u32 i = 0; i < cn; i++) vpush(extra, local[i]);
	/* the core::fmt of each value follows the arguments in the record */
	if (printing) for (u32 i = 0; i < cn; i++) vpush(extra, print_ops[i]);
	return set_type(n, r);
}
