/* Release C attributes are promises about the entire call, including defaults, hooks
   and code inserted by the generator. Walk checked arguments, which name those defaults
   even when they belong to another declaration. Unknown operations fail closed. */
enum { EF_UNKNOWN = EF_WRITES_MEM | EF_READS_MUT_GLOBAL | EF_MAY_TRAP | EF_UNKNOWN_CALL };

enum { LEN_LOOP = 1, LOCAL_HEADER_WRITE = 2 };

typedef struct { u32 caller, next; } EffectEdge; /* next is 1 + edge index, zero ends the list */
typedef struct {
	VecU32 functions, nodes;
	VEC(EffectEdge) edges;
	u32 *callers, *pending, *seen;
	u8 *scheduled, *pointer_used, *has_len_loop;
	u32 owner;
	U32Map hooks;   /* optional equality and ordered min/max/clamp call their hooks in gen */
} EffectGraph;

static void effect_function(EffectGraph *g, u32 d) {
	if (!g->scheduled[d]) { g->scheduled[d] = 1; vpush(g->functions, d); }
}

static void effect_edge(EffectGraph *g, u32 callee) {
	effect_function(g, callee);
	EffectEdge edge = {g->owner, g->callers[callee]};
	vpush(g->edges, edge);
	g->callers[callee] = g->edges.n;
	g->pending[g->owner]++;
}

static int builtin_effects(u32 bi, TypeId result) {
	switch (bi) {
	case BI_LEN: case BI_CAP: case BI_BYTE_SIZE: case BI_AS_BYTES: case BI_STR_AS_BYTES:
	case BI_AS_STR: case BI_PTR: case BI_SPLIT: case BI_EACH: case BI_EACH_INDEXED:
		return EF_READS_INDIRECT;
	case BI_SLICE: return EF_READS_INDIRECT | EF_MAY_TRAP;
	case BI_SOME: case BI_BUILD_FLAG: case BI_RANGE:
	case BI_WRAPPING_ADD: case BI_WRAPPING_SUB: case BI_WRAPPING_MUL:
	case BI_POPCOUNT: case BI_CTZ: case BI_CLZ: return 0;
	case BI_MIN: case BI_MAX: case BI_CLAMP:
		return type_is_float(result) ? EF_ENV : type_is_num(result) ? 0 : EF_READS_INDIRECT;
	case BI_ABS:
		if (type_is_float(result)) return EF_ENV;
		return !gen_unchecked && type_is_signed(result) ? EF_MAY_TRAP : 0;
	case BI_POP: case BI_CLEAR: case BI_SWAP_REMOVE: case BI_REMOVE_AT: case BI_DRAIN:
	case BI_REPLACE: case BI_TAKE_VALUE: case BI_MEM_WRITE: case BI_MOVE_OUT:
		return EF_WRITES_MEM | EF_MAY_TRAP;
	case BI_PUSH: case BI_ENSURE_CAP: case BI_INSERT_AT: case BI_RESIZE: case BI_REMOVE: case BI_PUT: case BI_FETCH_PUT:
	case BI_TRY_PUSH: case BI_TRY_INSERT_AT: case BI_TRY_RESIZE: case BI_TRY_PUT:
	case BI_TRY_PUSH_STR: case BI_PUSH_STR: case BI_SORT: case BI_SORT_BY:
	case BI_FREE: case BI_WITH_CAP: case BI_WITH_LEN: case BI_CLONE:
	case BI_PRINT: case BI_PRINTLN: case BI_EPRINTLN: case BI_FMT: case BI_WRITE:
	case BI_ASSERT: case BI_PANIC: case BI_DUMP:
	case BI_THREAD_SPAWN: case BI_THREAD_JOIN: case BI_THREAD_DETACH:
	case BI_CHAN_MAKE: case BI_CHAN_SEND: case BI_CHAN_RECV: case BI_CHAN_TRY_RECV:
	case BI_CHAN_CLOSE: case BI_CHAN_LEN: case BI_CHAN_EACH:
		/* Allocators, comparators, key hooks and formatters may themselves call foreign code. */
		return EF_UNKNOWN;
	default:
		/* Host libm can set errno, whose address a foreign caller can supply. */
		if (bi >= BI_SQRT && bi <= BI_FMOD) return EF_ENV | EF_MAY_TRAP | EF_READS_MUT_GLOBAL;
		return EF_UNKNOWN;
	}
}

static int local_set(u32 n, Sig *sg) {
	/* Only projections into the frame's own inline storage qualify. */
	while (NK(n) == N_FIELDX && !(node_cfl[n] & C_AUTODEREF)) n = NA(n);
	if (NK(n) != N_IDENT) return 0;
	u32 d = node_ref[n];
	return d >= sg->local_first && d < sg->local_end && decls.v[d].kind == D_LOCAL && (decls.v[d].flags & DF_MUT);
}

static int arith_effects(int op, TypeId t) {
	if (type_is_float(t)) return EF_ENV;
	if (op == T_SLASH || op == T_PERCENT || op == T_SLASHEQ) return EF_MAY_TRAP;
	if (!gen_unchecked && (op == T_PLUS || op == T_MINUS || op == T_STAR ||
			op == T_PLUSEQ || op == T_MINUSEQ || op == T_STAREQ)) return EF_MAY_TRAP;
	return 0;
}

static void effect_children(EffectGraph *g, u32 first, u32 count) {
	for (u32 i = 0; i < count; i++) vpush(g->nodes, extra.v[first + i]);
}

static int call_effects(EffectGraph *g, u32 n) {
	u32 flags = node_cfl[n], d = node_ref[n], rec = node_aux[n];
	if (rec == NONE) return EF_UNKNOWN | EF_CAST_MUT;
	if (flags & C_FNCALL) {
		vpush(g->nodes, NA(n));
		effect_children(g, rec, types.v[node_type[NA(n)]].count);
		return EF_UNKNOWN;
	}
	if (flags & C_BLOCKCALL) {
		effect_children(g, rec, types.v[decls.v[d].type].count);
		return EF_UNKNOWN;
	}
	if (flags & C_BUILTIN) {
		effect_children(g, rec + 1, extra.v[rec]);
		return builtin_effects(d, node_type[n]);
	}
	if (d == NONE && NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF) {
		effect_children(g, rec, types.v[node_type[n]].count);
		return 0;
	}
	if (d >= decls.n || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN)) return EF_UNKNOWN | EF_CAST_MUT;
	Sig *sg = &sigs.v[decls.v[d].aux];
	int ef = 0;
	for (u32 i = 0; i < sg->np; i++) {
		u32 arg = extra.v[rec + i];
		vpush(g->nodes, arg);
		/* gen_arg copies the slice header through a pointer even for an exact type match. */
		if (TK(sparams.v[sg->pstart + i].type) == TY_SLICE && arg != NONE &&
				node_type[arg] != NONE && TK(node_type[arg]) == TY_PTR) ef |= EF_READS_INDIRECT;
	}
	if (decls.v[d].kind == D_EXTERN) return EF_UNKNOWN;
	effect_edge(g, d);
	return ef;
}

/* A value read directly from a parameter, without an implicit address or conversion. */
static u32 loaded_param(u32 n) {
	if (n == NONE || (NK(n) != N_DEREF && !(NK(n) == N_FIELDX && (node_cfl[n] & C_AUTODEREF)))) return NONE;
	if (node_type[n] == NONE || !tsize(node_type[n]) || (node_cfl[n] & (C_FOLD | C_CONV | C_ADDR)) || (NF(n) & F_DUMP)) return NONE;
	u32 p = NA(n);
	if (NK(p) != N_IDENT || (NF(p) & F_DUMP) || (node_cfl[p] & (C_NARROW | C_CONV | C_ADDR | C_CAPTURE | C_FOLD))) return NONE;
	u32 d = node_ref[p];
	return d < decls.n && decls.v[d].kind == D_PARAM && TK(decls.v[d].type) == TY_PTR ? d : NONE;
}

/* Return the local bits and queue evaluated children. Explicit stacks keep long else-if
   chains and deep call graphs off the compiler's C stack. */
static int node_effects(EffectGraph *g, u32 n, Sig *sg) {
	u32 a = NA(n), b = NB(n), flags = node_cfl[n], d = node_ref[n];
	TypeId t = node_type[n];
	int ef = 0;
	if (NF(n) & F_DUMP) return EF_UNKNOWN | EF_CAST_MUT;
	if (flags & C_FOLD) return 0;
	if (flags & C_CONV) {
		TypeId to = conv_of(n);
		if (t != to && (type_is_float(t) || type_is_float(to))) ef |= EF_ENV;
		/* gen_slice_hdr may copy the header behind a pointer during argument conversion. */
		if (TK(t) == TY_PTR) ef |= EF_READS_INDIRECT;
	}
	u32 hook = u32map_get(&g->hooks, n);
	if (hook != NONE) effect_edge(g, hook);
	switch (NK(n)) {
	case N_IDENT: case N_QUAL:
		if (d < decls.n && decls.v[d].kind == D_PARAM) g->pointer_used[d] = 1;
		/* Even a constant global pointer can reach mutable storage. */
		if (d < decls.n && decls.v[d].kind == D_STATIC &&
				((decls.v[d].flags & DF_MUT) || (types.v[decls.v[d].type].flags & (TF_HOLDS_MEM | TF_NOCOPY))))
			ef |= EF_READS_MUT_GLOBAL;
		break;
	case N_BLOCK: case N_ARRAYLIT: effect_children(g, a, b); break;
	case N_ANONLIT: effect_children(g, node_aux[n], types.v[t].count); break;
	case N_FIXEDLIT: effect_children(g, b + 2, extra.v[b + 1]); break;
	case N_BLOCKEXPR: vpush(g->nodes, extra.v[a + 1 + extra.v[a]]); break;
	case N_CALL: case N_DOTCALL: ef |= call_effects(g, n); break;
	case N_IF:
		if (flags & (C_IF_THEN | C_IF_ELSE)) vpush(g->nodes, extra.v[b + !(flags & C_IF_THEN)]);
		else { vpush(g->nodes, a); effect_children(g, b, 2); }
		break;
	case N_IFAS: case N_MATCH:
		vpush(g->nodes, AS_LET(n)); vpush(g->nodes, a);
		if (vtype(a) != NONE && TK(vtype(a)) == TY_PTR) ef |= EF_READS_INDIRECT;
		if (NK(n) == N_MATCH) effect_children(g, b + 2, extra.v[b + 1]);
		else effect_children(g, b + 1, 3);
		break;
	case N_IFLET:
		if (vtype(extra.v[a]) != NONE && TK(vtype(extra.v[a])) == TY_PTR) ef |= EF_READS_INDIRECT;
		effect_children(g, a, 3); vpush(g->nodes, extra.v[a + 4]); break;
	case N_IS: ef |= EF_READS_INDIRECT; vpush(g->nodes, b); break;
	case N_ORELSE: vpush(g->nodes, a); vpush(g->nodes, extra.v[b + 2]); break;
	case N_LOOP: ef |= EF_MAY_TRAP; vpush(g->nodes, a); break;
	case N_WHILE: ef |= EF_MAY_TRAP; vpush(g->nodes, a); vpush(g->nodes, extra.v[b]); break;
	case N_FOR: {
		if (node_aux[n] == NONE) return EF_UNKNOWN;
		u32 nv = extra.v[a], rec = node_aux[n], kind = extra.v[rec];
		switch (kind) {
		case FK_RANGE: break;
		case FK_FIXED: case FK_FIXED_PTR: ef |= EF_READS_INDIRECT; break;
		case FK_ARRAY: case FK_ARRAY_PTR: case FK_STR: case FK_SPLIT:
			g->has_len_loop[g->owner] |= LEN_LOOP;
			ef |= EF_READS_INDIRECT;
			break;
		default: ef |= EF_MAY_TRAP | EF_READS_INDIRECT; break;
		}
		if (kind == FK_CHAN || kind == FK_CHAN_FREE || kind == FK_DRAIN || kind == FK_MAP_RELEASE || kind == FK_ARRAY_RELEASE)
			ef |= EF_WRITES_MEM | EF_READS_MUT_GLOBAL;
		/* a channel loop receives like BI_CHAN_RECV, which is EF_UNKNOWN */
		if (kind == FK_CHAN || kind == FK_CHAN_FREE) ef |= EF_UNKNOWN_CALL;
		vpush(g->nodes, extra.v[a + 2 + nv]);
		if (kind == FK_INLINE || kind == FK_RANGE || kind == FK_SPLIT || kind == FK_MAP_RELEASE || kind == FK_ARRAY_RELEASE)
			vpush(g->nodes, extra.v[a + 1 + nv]);
		else vpush(g->nodes, extra.v[rec + 2 + nv]);
		break;
	}
	case N_SET:
		if ((NF(n) & F_UNSAFEFN) || !local_set(a, sg)) ef |= EF_WRITES_MEM;
		else if (!is_scalar(node_type[a]) || NK(a) == N_FIELDX)
			g->has_len_loop[g->owner] |= LOCAL_HEADER_WRITE;
		if (NX(n) != T_EQ) ef |= arith_effects(NX(n), node_type[a]);
		vpush(g->nodes, a); vpush(g->nodes, b); break;
	case N_BIN:
		if (vtype(a) != NONE && (flags & C_OPTCMP || TK(vtype(a)) == TY_STR)) ef |= EF_READS_INDIRECT;
		if (vtype(a) != NONE) ef |= arith_effects(NX(n), vtype(a));
		vpush(g->nodes, a); vpush(g->nodes, b); break;
	case N_UN:
		if (NX(n) == T_MINUS && (NK(a) != N_INT || (node_cfl[a] & C_CONV))) ef |= arith_effects(T_MINUS, t);
		vpush(g->nodes, a); break;
	case N_INDEX: {
		TypeId base = node_type[a];
		if (base == NONE) return EF_UNKNOWN;
		if (TK(base) == TY_PTR) base = types.v[base].a;
		if (TK(base) == TY_MAP) ef |= EF_UNKNOWN;
		else {
			ef |= EF_READS_INDIRECT;
			if (!build_release || unchecked_slice_inner(base) == NONE) ef |= EF_MAY_TRAP;
		}
		vpush(g->nodes, a); vpush(g->nodes, b); break;
	}
	case N_CAST:
		/* A bitcast can also reconstruct a niche pointer (?*T) from an integer. */
		if (TK(t) == TY_PTR || (vtype(b) != NONE && TK(vtype(b)) == TY_PTR) ||
				(NX(n) == CAST_BITS && ((types.v[t].flags | types.v[vtype(b)].flags) & TF_HOLDS_MEM)))
			ef |= EF_PTR_CAST;
		if ((types.v[t].flags & TF_HAS_MUT) || (TK(t) == TY_PTR && types.v[t].b))
			ef |= EF_CAST_MUT | EF_WRITES_MEM | EF_READS_MUT_GLOBAL;
		if (NX(n) == CAST_VARIANT || (NX(n) == CAST_CHECKED && !gen_unchecked &&
				((type_is_int(t) && !widen_fits(vtype(b), t)) || (vtype(b) == TYPE_F64 && t == TYPE_F32)))) ef |= EF_MAY_TRAP;
		if ((type_is_float(t) || type_is_float(vtype(b))) ||
				(TK(vtype(b)) == TY_PTR && type_is_int(t))) ef |= EF_ENV;
		vpush(g->nodes, b); break;
	case N_DEREF: ef |= EF_READS_INDIRECT; vpush(g->nodes, a); break;
	case N_FIELDX:
		if (flags & C_AUTODEREF) ef |= EF_READS_INDIRECT;
		vpush(g->nodes, a); break;
	case N_ADDR: case N_MARK:
		if ((NF(n) & F_UNSAFEFN) && ((NF(n) & F_MUT) || NX(n) == MARK_MUT || b)) ef |= EF_WRITES_MEM;
		vpush(g->nodes, a); break;
	case N_LET: case N_RETURN:
		/* A scalar copied out of *p can reach foreign code without exposing p itself. */
		if (loaded_param(a) != NONE && (type_is_num(node_type[a]) || node_type[a] == TYPE_BOOL))
			ef |= EF_READS_INDIRECT;
		else vpush(g->nodes, a);
		break;
	case N_ARM: case N_EXPRSTMT: case N_NAMED: case N_ALLOC: case N_UNSAFE:
		vpush(g->nodes, a); break;
	case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: case N_STR: case N_EMBED: case N_NONE:
	case N_TYPEREF: case N_SIZEOF: case N_CALLER_LOCATION: case N_BREAK: case N_CONTINUE: case N_USE: break;
	default: return EF_UNKNOWN | EF_CAST_MUT;
	}
	return ef;
}

static void local_effects(EffectGraph *g, u32 d) {
	Sig *sg = &sigs.v[decls.v[d].aux];
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	if (body == NONE || sg->local_first == NONE) { fn_effects[d] = EF_UNKNOWN; return; }
	u8 ef = 0;
	if (gen_shadow || (gen_memtrace && d == main_decl)) ef |= EF_WRITES_MEM | EF_READS_MUT_GLOBAL | EF_MAY_TRAP;
	for (u32 i = 0; i < sg->np; i++) {
		SigParam *sp = &sparams.v[sg->pstart + i];
		TypeId pt = sp->type;
		if ((TK(pt) == TY_PTR && types.v[pt].b) || TK(pt) == TY_CHANNEL || type_is_nocopy(pt) ||
				((sp->mut || type_is_own(pt)) && (types.v[pt].flags & TF_HAS_MUT))) ef |= EF_WRITES_MEM;
		if (i < 64 && TK(pt) == TY_PTR && !types.v[pt].b &&
				TK(types.v[pt].a) != TY_CHANNEL && !type_is_nocopy(types.v[pt].a))
			param_ro[d] |= (u64)1 << i;
	}
	g->owner = d;
	vpush(g->nodes, body);
	while (g->nodes.n) {
		u32 n = g->nodes.v[--g->nodes.n];
		if (n == NONE || g->seen[n] == d + 1) continue;
		g->seen[n] = d + 1;
		ef |= node_effects(g, n, sg);
	}
	fn_effects[d] = ef;
}

/* GCC access(read_only) also promises valid, initialized storage even when the pointer
   is merely forwarded or compared. Only claim that for parameters read at entry. */
static int entry_read_expr(u32 n, Sig *sg, u64 *mask) {
	if (n == NONE || (NF(n) & F_DUMP) || (node_cfl[n] & (C_CAPTURE | C_CONV | C_ADDR | C_NARROW))) return 0;
	if (node_cfl[n] & C_FOLD) return 1;   /* the unfolded children are never evaluated */
	u32 d = loaded_param(n);
	if (d != NONE && is_scalar(node_type[n]) && !(NK(n) == N_FIELDX && field_off(n))) {
		for (u32 i = 0; i < sg->np && i < 64; i++)
			if (sparams.v[sg->pstart + i].decl == d) *mask |= (u64)1 << i;
		return 1;
	}
	switch (NK(n)) {
	case N_INT: case N_FLOAT: case N_CHAR: case N_BOOL: case N_NONE: case N_SIZEOF:
	case N_IDENT: case N_QUAL: return 1;
	case N_FIELDX:
		return !(node_cfl[n] & C_AUTODEREF) && entry_read_expr(NA(n), sg, mask);
	case N_UN:
		return entry_read_expr(NA(n), sg, mask) &&
			!(NX(n) == T_MINUS && !gen_unchecked && type_is_signed(node_type[n]));
	case N_BIN: {
		if (node_cfl[n] & C_OPTCMP) return 0;
		if (!entry_read_expr(NA(n), sg, mask) || NX(n) == T_AND || NX(n) == T_OR) return 0;
		if (!entry_read_expr(NB(n), sg, mask)) return 0;
		TypeId t = vtype(NA(n));
		return t != NONE && is_scalar(t) && !(arith_effects(NX(n), t) & (EF_ENV | EF_MAY_TRAP));
	}
	case N_CAST:
		return entry_read_expr(NB(n), sg, mask) && NX(n) != CAST_VARIANT &&
			!(NX(n) == CAST_CHECKED && !gen_unchecked);
	default: return 0;
	}
}

static u64 entry_read_param(Sig *sg) {
	u32 body = extra.v[NA(sg->node) + 3];
	u64 mask = 0;
	for (u32 j = 0; j < NB(body); j++) {
		u32 stmt = extra.v[NA(body) + j];
		if ((NF(stmt) & F_DUMP) || (node_cfl[stmt] & (C_CAPTURE | C_FOLD))) break;
		if (NK(stmt) == N_LET && entry_read_expr(NA(stmt), sg, &mask)) continue;
		if (NK(stmt) == N_RETURN || NK(stmt) == N_WHILE ||
				(NK(stmt) == N_IF && !(node_cfl[stmt] & (C_IF_THEN | C_IF_ELSE))))
			entry_read_expr(NA(stmt), sg, &mask);
		break;
	}
	return mask;
}

/* Recognize the parameter occurrence, not just its type: a *T may be returned,
   stashed by another call, or cast to *mut T. Only a copied scalar can escape here. */
static void mark_scalar_deref(u8 *use, u32 a) {
	u32 d = loaded_param(a);
	if (d == NONE || !(type_is_num(node_type[a]) || node_type[a] == TYPE_BOOL)) return;
	u32 p = NA(a);
	if ((NF(p) & F_DUMP) || ((node_cfl[a] | node_cfl[p]) & (C_CAPTURE | C_ADDR))) return;
	use[p] = param_deref_only[d] = 1;
}

typedef struct { u32 caller_p, next; } ParamEdge;
typedef VEC(ParamEdge) ParamEdges;

static void mark_call_derefs(u8 *use, u32 *heads, ParamEdges *edges, u32 n) {
	u32 rec = node_aux[n], d = node_ref[n], fl = node_cfl[n];
	if (rec == NONE || node_type[n] == NONE || (fl & C_FOLD)) return;
	Sig *sg = NULL;
	u32 np;
	if (fl & C_BUILTIN) {
		np = extra.v[rec++];
	} else if (fl & C_FNCALL) {
		np = types.v[node_type[NA(n)]].count;
	} else if (fl & C_BLOCKCALL) {
		np = types.v[decls.v[d].type].count;
	} else if (d == NONE && NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF) {
		np = types.v[node_type[n]].count;
	} else if (d < decls.n && (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN)) {
		sg = &sigs.v[decls.v[d].aux];
		np = sg->np;
		if (decls.v[d].kind == D_EXTERN || (fl & C_INLINE)) sg = NULL;
	} else return;

	for (u32 i = 0; i < np; i++) {
		u32 arg = extra.v[rec + i];
		mark_scalar_deref(use, arg);
		if (!sg || arg == NONE || NK(arg) != N_IDENT || (NF(arg) & F_DUMP) ||
				(node_cfl[arg] & (C_CONV | C_ADDR | C_CAPTURE | C_NARROW))) continue;
		u32 cp = node_ref[arg];
		SigParam *sp = &sparams.v[sg->pstart + i];
		if (cp >= decls.n || decls.v[cp].kind != D_PARAM || TK(decls.v[cp].type) != TY_PTR ||
				sp->decl >= decls.n || TK(sp->type) != TY_PTR) continue;
		use[arg] = param_deref_only[cp] = 1;
		ParamEdge edge = {cp, heads[sp->decl]};
		vpush(*edges, edge);
		heads[sp->decl] = edges->n;
	}
}

static void find_deref_only_params(void) {
	u8 *use = xcalloc(nodes.n + 1);
	u32 *heads = xcalloc((decls.n + 1) * sizeof *heads);
	ParamEdges edges = {0};
	VecU32 work = {0};
	param_deref_only = xcalloc(decls.n + 1);
	for (u32 n = 0; n < nodes.n; n++) {
		switch (NK(n)) {
		case N_SET: case N_BIN:
			mark_scalar_deref(use, NB(n));
			/* fall through */
		case N_LET: case N_RETURN: case N_UN: case N_IF: case N_WHILE:
			mark_scalar_deref(use, NA(n));
			break;
		case N_CAST: mark_scalar_deref(use, NB(n)); break;
		case N_CALL: case N_DOTCALL: mark_call_derefs(use, heads, &edges, n); break;
		}
	}
	for (u32 n = 0; n < nodes.n; n++)
		if ((NK(n) == N_IDENT || NK(n) == N_QUAL) && node_ref[n] < decls.n && !use[n]) param_deref_only[node_ref[n]] = 0;
	for (u32 d = 0; d < decls.n; d++)
		if (heads[d] && !param_deref_only[d]) vpush(work, d);
	while (work.n) {
		u32 d = work.v[--work.n];
		for (u32 e = heads[d]; e; e = edges.v[e - 1].next) {
			u32 cp = edges.v[e - 1].caller_p;
			if (param_deref_only[cp]) { param_deref_only[cp] = 0; vpush(work, cp); }
		}
	}
	free(use); free(heads); free(edges.v); free(work.v);
}

static int flat_type(TypeId t) {
	return t != NONE && (types.v[t].flags & TF_DONE) && !(types.v[t].flags & (TF_HOLDS_MEM | TF_NOCOPY));
}

enum { ROOT_UNKNOWN, ROOT_TEMP, ROOT_LOCAL };
typedef struct { u8 kind; u32 decl, off, size; } ArgRoot;

static ArgRoot arg_root(u32 arg) {
	ArgRoot unk = {ROOT_UNKNOWN, NONE, 0, 0};
	u32 bad = C_CONV | C_NARROW | C_CAPTURE | C_FOLD;
	while (arg != NONE && (NK(arg) == N_NAMED || NK(arg) == N_MARK)) {
		if ((NF(arg) & F_DUMP) || (node_cfl[arg] & (bad | C_ADDR | C_TEMP))) return unk;
		arg = NA(arg);
	}
	if (arg == NONE || (NF(arg) & F_DUMP) || (node_cfl[arg] & bad)) return unk;
	u32 p = arg;
	if (NK(arg) == N_ADDR) {
		p = NA(arg);
		if (p == NONE || (NF(p) & F_DUMP) || (node_cfl[p] & bad)) return unk;
	} else if (!(node_cfl[arg] & C_ADDR)) return unk;
	TypeId t = node_type[p];
	if (t == NONE || !tsize(t)) return unk;
	if (node_cfl[arg] & C_TEMP) {
		/* to_mem spills a scalar, but can reuse an aggregate place (e.g. { pair }).
		   Only literal struct construction guarantees a fresh aggregate slot here. */
		if (is_scalar(t) || NK(p) == N_ANONLIT || (NK(p) == N_CALL && NK(NA(p)) == N_TYPEREF &&
				node_ref[p] == NONE && !(node_cfl[p] & (C_BUILTIN | C_FNCALL | C_BLOCKCALL | C_INLINE))))
			return (ArgRoot){ROOT_TEMP, NONE, 0, 0};
		return unk;
	}
	u32 size = tsize(t), off = 0;
	while (NK(p) == N_FIELDX) {
		if ((NF(p) & F_DUMP) || (node_cfl[p] & (bad | C_AUTODEREF | C_TEMP))) return unk;
		off += field_off(p);
		p = NA(p);
		if (p == NONE) return unk;
	}
	if (NK(p) != N_IDENT || (NF(p) & F_DUMP) || (node_cfl[p] & (bad | C_TEMP))) return unk;
	u32 d = node_ref[p];
	if (d >= decls.n || decls.v[d].kind != D_LOCAL) return unk;
	return (ArgRoot){ROOT_LOCAL, d, off, size};
}

static int roots_disjoint(ArgRoot a, ArgRoot b) {
	if (a.kind == ROOT_UNKNOWN || b.kind == ROOT_UNKNOWN) return 0;
	if (a.kind == ROOT_TEMP || b.kind == ROOT_TEMP || a.decl != b.decl) return 1;
	return (u64)a.off + a.size <= b.off || (u64)b.off + b.size <= a.off;
}

static void infer_param_noalias(EffectGraph *g) {
	u32 nd = decls.n + 1;
	param_noalias = xcalloc(nd * sizeof *param_noalias);
	u8 *closed = xcalloc(nd), *seen_call = xcalloc(nd);
	u64 *ptr_mask = xcalloc(nd * sizeof *ptr_mask), *cand = xcalloc(nd * sizeof *cand);

	/* Address-taken functions and entries called by generated glue have unknown callers. */
	for (u32 i = 0; i < g->functions.n; i++) {
		u32 d = g->functions.v[i];
		closed[d] = !sigs.v[decls.v[d].aux].is_export && decls.v[d].hook == NONE;
	}
	if (main_decl < decls.n) closed[main_decl] = 0;
	if (main_err_op < decls.n) closed[main_err_op] = 0;
	for (u32 i = 0; i < test_decls.n; i++) if (test_decls.v[i] < decls.n) closed[test_decls.v[i]] = 0;
	for (u32 i = 0; i < test_err_ops.n; i++) if (test_err_ops.v[i] < decls.n) closed[test_err_ops.v[i]] = 0;
	for (u32 i = 1; i < opt_eqs.n; i += 2) if (opt_eqs.v[i] < decls.n) closed[opt_eqs.v[i]] = 0;
	for (u32 i = 1; i < sort_cmps.n; i += 2) if (sort_cmps.v[i] < decls.n) closed[sort_cmps.v[i]] = 0;
	for (u32 i = 0; i + 2 < key_ops.n; i += 3) {
		if (key_ops.v[i + 1] < decls.n) closed[key_ops.v[i + 1]] = 0;
		if (key_ops.v[i + 2] < decls.n) closed[key_ops.v[i + 2]] = 0;
	}
	for (u32 i = 0; i < deffmt_ops.n; i++) {
		u32 op = deffmt_ops.v[i];
		if (!(op & (PR_NAME | PR_BI | PR_DEF)) && op < decls.n) closed[op] = 0;
	}
	for (u32 n = 0; n < nodes.n; n++)
		if ((node_cfl[n] & C_FNADDR) && node_ref[n] < decls.n) closed[node_ref[n]] = 0;

	for (u32 i = 0; i < g->functions.n; i++) {
		u32 d = g->functions.v[i];
		if (!(fn_effects[d] & EF_WRITES_MEM) ||
				(fn_effects[d] & (EF_READS_MUT_GLOBAL | EF_UNKNOWN_CALL | EF_CAST_MUT | EF_PTR_CAST))) continue;
		Sig *sg = &sigs.v[decls.v[d].aux];
		if (sg->is_extern || sg->np > 64 || sg->local_first == NONE) continue;
		u64 pm = 0;
		int ok = 1;
		for (u32 j = 0; j < sg->np; j++) {
			TypeId t = sparams.v[sg->pstart + j].type;
			if (t == NONE) { ok = 0; break; }
			if (TK(t) == TY_BLOCK || TK(t) == TY_TEXT) continue;
			if (TK(t) == TY_PTR) { pm |= (u64)1 << j; t = types.v[t].a; }
			if (!flat_type(t)) { ok = 0; break; }
		}
		if (!ok || !pm) continue;
		ptr_mask[d] = pm;
		if (!(pm & (pm - 1))) param_noalias[d] = pm;
		else if (closed[d]) cand[d] = pm;
	}

	/* Inline bodies and default expressions can contain calls outside fn_order. */
	for (u32 n = 0; n < nodes.n; n++) {
		if (NK(n) != N_CALL && NK(n) != N_DOTCALL) continue;
		if (node_aux[n] == NONE || node_type[n] == NONE ||
				(node_cfl[n] & (C_FOLD | C_BUILTIN | C_FNCALL | C_BLOCKCALL | C_INLINE))) continue;
		u32 d = node_ref[n];
		if (d >= decls.n || !cand[d]) continue;
		seen_call[d] = 1;
		Sig *sg = &sigs.v[decls.v[d].aux];
		u64 pm = ptr_mask[d];
		ArgRoot roots[64];
		for (u32 i = 0; i < sg->np; i++)
			if ((pm >> i) & 1) roots[i] = arg_root(extra.v[node_aux[n] + i]);
		for (u32 i = 0; i < sg->np; i++) {
			if (!((cand[d] >> i) & 1)) continue;
			for (u32 j = 0; j < sg->np; j++) {
				if (j == i || !((pm >> j) & 1)) continue;
				if (!roots_disjoint(roots[i], roots[j])) { cand[d] &= ~((u64)1 << i); break; }
			}
		}
	}
	for (u32 i = 0; i < g->functions.n; i++) {
		u32 d = g->functions.v[i];
		if (cand[d] && seen_call[d]) param_noalias[d] = cand[d];
	}
	free(closed); free(seen_call); free(ptr_mask); free(cand);
}

static void infer_fn_effects(void) {
	u32 nd = decls.n + 1;
	EffectGraph g = {0};
	g.scheduled = xcalloc(nd);
	g.has_len_loop = xcalloc(nd);
	g.pointer_used = xcalloc(nd);
	g.callers = xcalloc(nd * sizeof *g.callers);
	g.pending = xcalloc(nd * sizeof *g.pending);
	g.seen = xcalloc((nodes.n + 1) * sizeof *g.seen);
	fn_effects = xrealloc(NULL, nd);
	memset(fn_effects, EF_UNKNOWN, nd);   /* a signature outside the checked graph promises nothing */
	param_ro = xcalloc(nd * sizeof *param_ro);
	find_deref_only_params();
	for (u32 i = 0; i < opt_eqs.n; i += 2) u32map_put(&g.hooks, opt_eqs.v[i], opt_eqs.v[i + 1]);
	for (u32 i = 0; i < sort_cmps.n; i += 2) u32map_put(&g.hooks, sort_cmps.v[i], sort_cmps.v[i + 1]);
	for (u32 i = 0; i < fn_order.n; i++) effect_function(&g, fn_order.v[i]);
	for (u32 i = 0; i < g.functions.n; i++) local_effects(&g, g.functions.v[i]);

	/* Peel leaves. Exactly the cycles and their transitive callers retain an outgoing
	   edge, so all of them may diverge, independently of their memory effects. */
	VecU32 work = {0};
	for (u32 i = 0; i < g.functions.n; i++) {
		u32 d = g.functions.v[i];
		if (!g.pending[d]) vpush(work, d);
	}
	while (work.n) {
		u32 d = work.v[--work.n];
		for (u32 j = g.callers[d]; j; j = g.edges.v[j - 1].next) {
			u32 c = g.edges.v[j - 1].caller;
			fn_effects[c] |= fn_effects[d];
			if (!--g.pending[c]) vpush(work, c);
		}
	}
	for (u32 i = 0; i < g.functions.n; i++) {
		u32 d = g.functions.v[i];
		if (g.pending[d]) { fn_effects[d] |= EF_MAY_TRAP; vpush(work, d); }
	}
	while (work.n) {
		u32 d = work.v[--work.n];
		for (u32 j = g.callers[d]; j; j = g.edges.v[j - 1].next) {
			u32 c = g.edges.v[j - 1].caller;
			if (fn_effects[d] & ~fn_effects[c]) {
				fn_effects[c] |= fn_effects[d];
				vpush(work, c);
			}
		}
	}
	/* These loops reload their header. Account for writers discovered in callees. */
	for (u32 i = 0; i < g.functions.n; i++) {
		u32 d = g.functions.v[i];
		if ((g.has_len_loop[d] & LEN_LOOP) && !(fn_effects[d] & EF_MAY_TRAP) &&
				((fn_effects[d] & EF_WRITES_MEM) || (g.has_len_loop[d] & LOCAL_HEADER_WRITE))) {
			fn_effects[d] |= EF_MAY_TRAP;
			vpush(work, d);
		}
	}
	while (work.n) {
		u32 d = work.v[--work.n];
		for (u32 j = g.callers[d]; j; j = g.edges.v[j - 1].next) {
			u32 c = g.edges.v[j - 1].caller;
			if (fn_effects[c] & EF_MAY_TRAP) continue;
			fn_effects[c] |= EF_MAY_TRAP;
			vpush(work, c);
		}
	}
	for (u32 i = 0; i < g.functions.n; i++) {
		u32 d = g.functions.v[i];
		if (fn_effects[d] & EF_CAST_MUT) param_ro[d] = 0;
		else if (param_ro[d] && (fn_effects[d] & EF_UNKNOWN_CALL)) {
			Sig *sg = &sigs.v[decls.v[d].aux];
			for (u32 j = 0; j < sg->np && j < 64; j++)
				if (g.pointer_used[sparams.v[sg->pstart + j].decl]) param_ro[d] &= ~((u64)1 << j);
		}
	}
	infer_param_noalias(&g);
	free(g.has_len_loop); free(g.scheduled); free(g.pointer_used); free(g.pending); free(g.seen); free(g.callers); free(g.edges.v);
	free(g.nodes.v); free(g.functions.v); free(work.v); free(g.hooks.slots);
}

static void free_fn_effects(void) {
	free(fn_effects); fn_effects = NULL;
	free(param_ro); param_ro = NULL;
	free(param_noalias); param_noalias = NULL;
	free(param_deref_only); param_deref_only = NULL;
}
