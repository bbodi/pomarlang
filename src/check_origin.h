/* Conservative allocation origins, after body checking. This proves destinations, not last uses:
   copying a header still shares its buffer. Unknown origins retain the ordinary in(...) diagnostic.

   A constructor summary says only that all its inline buffers were allocated in the caller's arena.
   Pool/Array elements are deliberately NOT part of that summary: their headers can refer elsewhere.
   Header replacement, writable aliases and calls feed a reverse dependency graph. Any unknown write
   invalidates its dependants, including aliases made before a branch or loop. No flow fixed point or
   runtime representation is needed. The graph and summaries are built only for pending stores. */
typedef struct { u32 from, next; } OriginEdge;
static u32 *og_def, *og_head, *og_ret;
static u8 *og_bad, *og_state, *og_rebound, *og_elem, *og_pstate;
static int *og_cache;
static u32 *og_pcache;
static VEC(OriginEdge) og_edges;
static VecU32 og_work;

static int og_memory(TypeId t) {
	return t != NONE && t != T_BAD_ID && (types.v[t].flags & TF_HOLDS_MEM);
}
static void og_invalidate(u32 d) {
	if (d < decls.n && !og_bad[d]) { og_bad[d] = 1; vpush(og_work, d); }
}
static void og_depend(u32 from, u32 on) {
	if (from >= decls.n || on >= decls.n) return;
	OriginEdge e = {from, og_head[on]};
	vpush(og_edges, e); og_head[on] = og_edges.n;
}
/* The header whose storage this expression addresses. Stop at a container element: replacing
   an element's image does not replace the pool's own storage. A pointer local is an alias node. */
static u32 og_header(u32 n) {
	if (n == NONE) return NONE;
	switch (NK(n)) {
	case N_IDENT: return node_cfl[n] & C_BUILTIN ? NONE : node_ref[n];   /* a bare none names no declaration */
	case N_MARK: case N_NAMED: case N_UNSAFE: case N_ADDR: return og_header(NA(n));
	case N_FIELDX: case N_DEREF: return og_header(NA(n));
	case N_CAST: return og_header(NB(n));
	case N_INDEX:
		if (types.v[node_type[NA(n)]].kind == TY_FIXED) return og_header(NA(n));
		return NONE;
	default: return NONE;
	}
}
/* Conditional aliases may name several headers. Invalidate every possibility, including
   aliases assigned in a loop after an earlier use. A bounded walk falls back to no proofs. */
static int og_opaque;
static void og_aliases(u32 n, u32 on, u32 fuel) {
	if (n == NONE) return;
	if (!fuel) { og_opaque = 1; return; }
	u32 root = og_header(n);
	if (root < decls.n) { if (on == NONE) og_invalidate(root); else og_depend(root, on); return; }
	switch (NK(n)) {
	case N_MARK: case N_ADDR: case N_DEREF: case N_FIELDX: case N_NAMED: case N_UNSAFE: case N_EXPRSTMT:
		og_aliases(NA(n), on, fuel - 1); break;
	case N_CAST: case N_IN: og_aliases(NB(n), on, fuel - 1); break;
	case N_BLOCK:
		if (NB(n)) og_aliases(extra.v[NA(n) + NB(n) - 1], on, fuel - 1);
		break;
	case N_IF:
		if (NB(n) != NONE) { og_aliases(extra.v[NB(n)], on, fuel - 1); og_aliases(extra.v[NB(n) + 1], on, fuel - 1); }
		break;
	case N_IFAS:
		og_aliases(extra.v[NB(n) + 1], on, fuel - 1); og_aliases(extra.v[NB(n) + 2], on, fuel - 1); break;
	case N_IFLET:
		og_aliases(extra.v[NA(n) + 1], on, fuel - 1); og_aliases(extra.v[NA(n) + 2], on, fuel - 1); break;
	case N_ORELSE:
		og_aliases(NA(n), on, fuel - 1); og_aliases(extra.v[NB(n) + 2], on, fuel - 1); break;
	case N_MATCH:
		for (u32 i = 0; i < extra.v[NB(n) + 1]; i++) og_aliases(NA(extra.v[NB(n) + 2 + i]), on, fuel - 1);
		break;
	default: break;
	}
}
static int og_mutptr(TypeId t) { return t != NONE && types.v[t].kind == TY_PTR && types.v[t].b; }
/* These builtins mutate contents/length only, or return a view. None replaces a buffer pointer. */
static int og_preserves(u32 b) {
	switch (b) {
	case BI_PUSH: case BI_POP: case BI_INSERT_AT: case BI_REMOVE_AT: case BI_SWAP_REMOVE:
	case BI_CLEAR: case BI_RESIZE: case BI_PUT: case BI_REMOVE: case BI_PUSH_STR:
	case BI_PTR_AT: case BI_PTR_AT_MUT: case BI_GET_PTR: case BI_SLICE: case BI_PTR:
	case BI_AS_BYTES: case BI_AS_BYTES_MUT: case BI_AS_STR: case BI_STR_AS_BYTES:
	case BI_POOL_INSERT: case BI_POOL_REMOVE: case BI_POOL_CLEAR:
	case BI_POOL_INDEX: case BI_POOL_INDEX_MUT: return 1;
	default: return 0;
	}
}
static void og_call_effect(u32 n) {
	u32 rec = node_aux[n], fn = node_ref[n];
	if (rec == NONE) return;
	if (node_cfl[n] & C_BUILTIN) {
		/* Only writable pointer arguments can replace an inline header. A pointer stored into a
		   container can escape too; conservatively invalidate it even for preserving builtins. */
		for (u32 i = 0; i < extra.v[rec]; i++) {
			u32 a = extra.v[rec + 1 + i];
			if (og_mutptr(node_type[a]) && (!og_preserves(fn) || i != 0)) og_aliases(a, NONE, 128);
		}
		return;
	}
	if (fn >= decls.n || (node_cfl[n] & C_FNCALL) || (decls.v[fn].kind != D_FN && decls.v[fn].kind != D_EXTERN)) {
		/* Unknown function/block calls can replace any writable argument header. */
		if (node_cfl[n] & (C_FNCALL | C_BLOCKCALL)) {
			TypeId t = node_cfl[n] & C_BLOCKCALL ? decls.v[fn].type : node_type[NA(n)];
			if (t != NONE && (types.v[t].kind == TY_FNPTR || types.v[t].kind == TY_BLOCK))
				for (u32 i = 0; i < types.v[t].count && i < 64; i++) {
					u32 a = extra.v[rec + i];
					if (a != NONE && og_mutptr(tfields.v[types.v[t].fields + i].type)) og_aliases(a, NONE, 128);
				}
		}
		return;
	}
	Sig *s = &sigs.v[decls.v[fn].aux];
	for (u32 i = 0; i < s->np; i++) {
		SigParam *p = &sparams.v[s->pstart + i];
		u32 a = extra.v[rec + i];
		if (a == NONE || !og_mutptr(p->type)) continue;
		if (decls.v[fn].kind == D_EXTERN || p->decl >= decls.n || decls.v[p->decl].kind != D_PARAM || (decls.v[fn].flags & DF_BUILTIN)) og_aliases(a, NONE, 128);
		else og_aliases(a, p->decl, 128);
	}
}

/* -1 unknown, -2 no inline memory, otherwise an arena depth relative to this function. */
static int og_value(u32 n, int depth, u32 fuel);
static int og_place(u32 n, int depth, u32 fuel);
static int og_join(int a, int b) {
	if (a == -2) return b;
	if (b == -2) return a;
	return a == b ? a : -1;
}
/* A pointer to an element of the iterated container c: into c's buffer, or into a fixed array's place. */
static int og_elem_of(u32 c, int depth, u32 fuel) {
	while (NK(c) == N_ADDR || NK(c) == N_MARK) c = NA(c);
	TypeId t = node_type[c];
	if (types.v[t].kind == TY_PTR) return -1;
	return types.v[t].kind == TY_FIXED ? og_place(c, depth, fuel) : og_value(c, depth, fuel);
}
static int og_local(u32 d, u32 fuel) {
	if (!fuel || d >= decls.n || decls.v[d].kind != D_LOCAL || (types.v[decls.v[d].type].kind == TY_PTR ? og_rebound[d] : og_bad[d]) || og_def[d] == NONE) return -1;
	if (og_state[d] == 2) return og_cache[d];
	if (og_state[d]) return -1;
	og_state[d] = 1;
	int r = og_elem[d] ? og_elem_of(og_def[d], decls.v[d].aux2, fuel - 1) : og_value(og_def[d], decls.v[d].aux2, fuel - 1);
	og_state[d] = 2; return og_cache[d] = r;
}
static int og_summary(u32 d, u32 fuel) {
	if (!fuel || d >= decls.n || decls.v[d].kind != D_FN || og_ret[d] == 0) return -1;
	if (og_state[d] == 2) return og_cache[d];
	if (og_state[d]) return -1;   /* recursive constructors remain unknown */
	og_state[d] = 1;
	int r = -2;
	for (u32 i = og_ret[d]; i; i = og_ret[decls.n + i])
		r = og_join(r, (origin_returns.v[i - 1].redirect ? -1 : og_value(origin_returns.v[i - 1].val, 0, fuel - 1)));
	og_state[d] = 2; return og_cache[d] = r;
}
/* Where a function's returned pointer points, in terms of its parameters. TARGET(p): at or inline in
   what pointer parameter p points to. BUF(p): in a buffer held inline by p (by value) or by p's target.
   FRESH: in a buffer this function allocated, so in the caller's arena. Elements of buffers stay unknown. */
#define OGP_UNKNOWN NONE
#define OGP_NONE (NONE - 1)
#define OGP_FRESH (NONE - 2)
#define OGP_BUF 0x40000000u
static u32 og_param(u32 n, u32 fuel);
static u32 og_pbuf(u32 n, u32 fuel);
static int og_ptrtype(TypeId t) {
	if (t == NONE || t >= types.n) return 0;
	while (types.v[t].kind == TY_OPT || types.v[t].kind == TY_RESULT) t = types.v[t].a;
	return types.v[t].kind == TY_PTR;
}
/* an orelse branch that leaves: the value is the subject's */
static int og_diverges(u32 rhs) {
	if (NK(rhs) == N_RETURN || NK(rhs) == N_BREAK || NK(rhs) == N_CONTINUE) return 1;
	TypeId t = node_type[rhs];
	return t != NONE && t < types.n && types.v[t].kind == TY_NEVER;
}
static u32 og_pjoin(u32 a, u32 b) {
	if (a == OGP_NONE) return b;
	if (b == OGP_NONE) return a;
	return a == b ? a : OGP_UNKNOWN;
}
static u32 og_to_buf(u32 r) {
	if (r == OGP_FRESH) return r;
	if (r >= OGP_FRESH || (r & OGP_BUF) || og_bad[r]) return OGP_UNKNOWN;
	return r | OGP_BUF;
}
/* the address of a place */
static u32 og_pplace(u32 n, u32 fuel) {
	if (!fuel || n == NONE) return OGP_UNKNOWN;
	switch (NK(n)) {
	case N_MARK: return og_pplace(NA(n), fuel - 1);
	case N_FIELDX: return node_cfl[n] & C_AUTODEREF ? og_param(NA(n), fuel - 1) : og_pplace(NA(n), fuel - 1);
	case N_INDEX: return types.v[node_type[NA(n)]].kind == TY_FIXED ? og_pplace(NA(n), fuel - 1) : og_pbuf(NA(n), fuel - 1);
	case N_DEREF: return og_param(NA(n), fuel - 1);
	default: return OGP_UNKNOWN;
	}
}
/* the buffer of a container expression */
static u32 og_pbuf(u32 n, u32 fuel) {
	if (!fuel || n == NONE) return OGP_UNKNOWN;
	if (types.v[node_type[n]].kind == TY_PTR) return og_to_buf(og_param(n, fuel - 1));
	switch (NK(n)) {
	case N_MARK: case N_NAMED: case N_UNSAFE: return og_pbuf(NA(n), fuel - 1);
	case N_IDENT: {
		u32 d = node_ref[n];
		if ((node_cfl[n] & C_BUILTIN) || d >= decls.n || og_bad[d] || og_rebound[d]) return OGP_UNKNOWN;
		if (decls.v[d].kind == D_PARAM) return d | OGP_BUF;
		if (decls.v[d].kind != D_LOCAL || og_def[d] == NONE || og_elem[d]) return OGP_UNKNOWN;
		return og_pbuf(og_def[d], fuel - 1);
	}
	case N_FIELDX: return node_cfl[n] & C_AUTODEREF ? og_to_buf(og_param(NA(n), fuel - 1)) : og_pbuf(NA(n), fuel - 1);
	case N_INDEX: return types.v[node_type[NA(n)]].kind == TY_FIXED ? og_pbuf(NA(n), fuel - 1) : OGP_UNKNOWN;
	case N_DEREF: return og_to_buf(og_param(NA(n), fuel - 1));
	case N_ARRAYLIT: return types.v[node_type[n]].kind == TY_ARRAY ? OGP_FRESH : OGP_UNKNOWN;
	case N_CALL: case N_DOTCALL:
		if (node_aux[n] == NONE) return OGP_UNKNOWN;
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n];
			return b == BI_WITH_CAP || b == BI_WITH_LEN || b == BI_POOL_MAKE ? OGP_FRESH : OGP_UNKNOWN;
		}
		if (node_cfl[n] & C_FNCALL) return OGP_UNKNOWN;
		return og_summary(node_ref[n], fuel - 1) == 0 ? OGP_FRESH : OGP_UNKNOWN;
	default: return OGP_UNKNOWN;
	}
}
static u32 og_psummary(u32 d, u32 fuel) {
	if (!fuel || d >= decls.n || decls.v[d].kind != D_FN || og_ret[d] == 0) return OGP_UNKNOWN;
	if (og_pstate[d] == 2) return og_pcache[d];
	if (og_pstate[d]) return OGP_UNKNOWN;
	og_pstate[d] = 1;
	u32 r = OGP_NONE;
	for (u32 i = og_ret[d]; i; i = og_ret[decls.n + i]) {
		OriginReturn *ret = &origin_returns.v[i - 1];
		/* an error returned as a Result carries no pointer */
		r = og_pjoin(r, ret->redirect ? OGP_UNKNOWN : !og_ptrtype(node_type[ret->val]) ? OGP_NONE : og_param(ret->val, fuel - 1));
	}
	og_pstate[d] = 2; return og_pcache[d] = r;
}
static u32 og_param(u32 n, u32 fuel) {
	if (!fuel || n == NONE) return OGP_UNKNOWN;
	switch (NK(n)) {
	case N_MARK: case N_NAMED: case N_UNSAFE: return og_param(NA(n), fuel - 1);
	case N_CAST: return og_param(NB(n), fuel - 1);
	case N_IDENT: {
		u32 d = node_ref[n];
		if (node_cfl[n] & C_BUILTIN) return node_ref[n] == BI_NONE_V ? OGP_NONE : OGP_UNKNOWN;
		if (d >= decls.n) return OGP_UNKNOWN;
		TypeId t = decls.v[d].type;
		if (og_ptrtype(t) ? og_rebound[d] : og_bad[d]) return OGP_UNKNOWN;
		if (decls.v[d].kind == D_PARAM) return og_ptrtype(t) ? d : OGP_UNKNOWN;
		if (decls.v[d].kind != D_LOCAL || og_def[d] == NONE) return OGP_UNKNOWN;
		return og_elem[d] ? og_pbuf(og_def[d], fuel - 1) : og_param(og_def[d], fuel - 1);
	}
	case N_ADDR: return og_pplace(NA(n), fuel - 1);
	case N_DEREF: return og_param(NA(n), fuel - 1);
	case N_CALL: case N_DOTCALL: {
		u32 rec = node_aux[n];
		if (rec == NONE) return OGP_UNKNOWN;
		if (node_cfl[n] & C_BUILTIN) {
			switch (node_ref[n]) {
			case BI_NONE_V: case BI_ERR: return OGP_NONE;
			case BI_SOME: case BI_OK: return og_param(extra.v[rec + 1], fuel - 1);
			case BI_POOL_INDEX: case BI_POOL_INDEX_MUT: case BI_PTR_AT: case BI_PTR_AT_MUT: {
				u32 a = extra.v[rec + 1];
				while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
				return og_pbuf(a, fuel - 1);
			}
			default: return OGP_UNKNOWN;
			}
		}
		if (node_cfl[n] & C_FNCALL) return OGP_UNKNOWN;
		/* a callee's pointer result, carried over to this function's parameters */
		u32 fn = node_ref[n], s = og_psummary(fn, fuel - 1);
		if (s >= OGP_FRESH) return s;
		Sig *sg = &sigs.v[decls.v[fn].aux];
		for (u32 i = 0; i < sg->np; i++) if (sparams.v[sg->pstart + i].decl == (s & ~OGP_BUF)) {
			u32 a = extra.v[rec + i];
			if (a == NONE) return OGP_UNKNOWN;
			if (!(s & OGP_BUF)) return og_param(a, fuel - 1);
			while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
			return og_pbuf(a, fuel - 1);
		}
		return OGP_UNKNOWN;
	}
	case N_ORELSE: {
		u32 rhs = extra.v[NB(n) + 2];
		return og_pjoin(og_param(NA(n), fuel - 1), og_diverges(rhs) ? OGP_NONE : og_param(rhs, fuel - 1));
	}
	default: return OGP_UNKNOWN;
	}
}
/* a call returning a pointer, or a Maybe or Result of one: where it points, from the callee's summary */
static int og_ptr_call(u32 n, int depth, u32 fuel) {
	u32 fn = node_ref[n], rec = node_aux[n], s = og_psummary(fn, fuel);
	if (s == OGP_FRESH) return depth;
	if (s == OGP_NONE) return -2;
	if (s == OGP_UNKNOWN) return -1;
	Sig *sg = &sigs.v[decls.v[fn].aux];
	for (u32 i = 0; i < sg->np; i++) if (sparams.v[sg->pstart + i].decl == (s & ~OGP_BUF)) {
		u32 a = extra.v[rec + i];
		if (a == NONE) return -1;
		if (!(s & OGP_BUF)) return og_value(a, depth, fuel);
		while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
		return types.v[node_type[a]].kind == TY_PTR ? -1 : og_value(a, depth, fuel);
	}
	return -1;
}
static int og_place(u32 n, int depth, u32 fuel) {
	if (!fuel || n == NONE) return -1;
	switch (NK(n)) {
	case N_IDENT: {
		u32 d = node_ref[n];
		return d < decls.n && decls.v[d].kind == D_LOCAL ? (int)decls.v[d].aux2 : -1;
	}
	case N_MARK: return og_place(NA(n), depth, fuel - 1);
	case N_FIELDX:
		return node_cfl[n] & C_AUTODEREF ? og_value(NA(n), depth, fuel - 1) : og_place(NA(n), depth, fuel - 1);
	case N_DEREF: return og_value(NA(n), depth, fuel - 1);
	case N_INDEX:
		return types.v[node_type[NA(n)]].kind == TY_FIXED ? og_place(NA(n), depth, fuel - 1) : og_value(NA(n), depth, fuel - 1);
	default: return -1;
	}
}
static int og_value(u32 n, int depth, u32 fuel) {
	if (!fuel || n == NONE) return -1;
	TypeId t = node_type[n];
	if (!og_memory(t)) return -2;
	switch (NK(n)) {
	case N_IDENT:
		if (node_cfl[n] & C_BUILTIN) return node_ref[n] == BI_NONE_V ? -2 : -1;
		return og_local(node_ref[n], fuel - 1);
	case N_MARK: case N_NAMED: case N_UNSAFE: return og_value(NA(n), depth, fuel - 1);
	case N_ADDR: return og_place(NA(n), depth, fuel - 1);
	case N_FIELDX:
		/* A field in an inline aggregate inherits the aggregate's buffer summary. A field
		   read through a pointer has independent contents, not the pointer's target origin. */
		if (node_cfl[n] & C_AUTODEREF) return -1;
		return og_value(NA(n), depth, fuel - 1);
	case N_ARRAYLIT: return types.v[t].kind == TY_ARRAY ? depth : -1;
	case N_CALL: case N_DOTCALL: {
		u32 rec = node_aux[n];
		if (rec == NONE) return -1;
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n];
			switch (b) {
			case BI_WITH_CAP: case BI_WITH_LEN: case BI_POOL_MAKE: return depth;
			case BI_CLONE: return type_has_ptr(t) ? -1 : depth;
			case BI_POOL_INDEX: case BI_POOL_INDEX_MUT: case BI_PTR_AT: case BI_PTR_AT_MUT:
			case BI_SLICE: case BI_PTR: {
				u32 a = extra.v[rec + 1];
				while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
				return types.v[node_type[a]].kind == TY_PTR ? -1 : og_value(a, depth, fuel - 1);
			}
			case BI_NONE_V: return -2;
			case BI_SOME: case BI_OK: case BI_ERR: return og_value(extra.v[rec + 1], depth, fuel - 1);
			default: return -1;
			}
		}
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && types.v[t].kind == TY_STRUCT) {
			int r = -2;
			for (u32 i = 0; i < types.v[t].count; i++) {
				u32 a = extra.v[rec + i];
				if (a != NONE && og_memory(tfields.v[types.v[t].fields + i].type)) r = og_join(r, og_value(a, depth, fuel - 1));
			}
			return r;
		}
		if (node_cfl[n] & C_FNCALL) return -1;
		if (og_ptrtype(t)) return og_ptr_call(n, depth, fuel - 1);
		int r = og_summary(node_ref[n], fuel - 1);
		return r == 0 ? depth : r == -2 ? -2 : -1;
	}
	case N_ORELSE: {
		u32 rhs = extra.v[NB(n) + 2];
		return og_join(og_value(NA(n), depth, fuel - 1), og_diverges(rhs) ? -2 : og_value(rhs, depth, fuel - 1));
	}
	default: return -1;
	}
}
static int og_destination(u32 n, int depth) {
	while (NK(n) == N_MARK) n = NA(n);
	if (NK(n) == N_ADDR) {
		u32 a = NA(n);
		/* in(container) and builtin stores name the buffer, not its stack header. */
		if (type_has_buf(node_type[a]) && types.v[node_type[a]].kind != TY_STRUCT) return og_value(a, depth, 128);
		return og_place(a, depth, 128);
	}
	if (NK(n) == N_DEREF) return og_place(n, depth, 128);
	TypeId t = node_type[n];
	if (types.v[t].kind == TY_PTR && types.v[types.v[t].a].kind != TY_STRUCT && type_has_buf(types.v[t].a)) return -1;
	return og_value(n, depth, 128);
}
static void check_origins(void) {
	if (!origin_stores.n) return;
	u32 nd = decls.n;
	og_def = xrealloc(NULL, nd * sizeof *og_def); memset(og_def, 0xff, nd * sizeof *og_def);
	og_head = xcalloc((nd + 1) * sizeof *og_head);
	og_ret = xcalloc((nd + origin_returns.n + 1) * sizeof *og_ret);
	og_rebound = xcalloc(nd + 1); og_bad = xcalloc(nd + 1); og_state = xcalloc(nd + 1);
	og_elem = xcalloc(nd + 1); og_pstate = xcalloc(nd + 1);
	og_cache = xcalloc((nd + 1) * sizeof *og_cache); og_pcache = xcalloc((nd + 1) * sizeof *og_pcache);
	og_edges.n = og_work.n = 0; og_opaque = 0;
	for (u32 n = 0; n < nodes.n; n++) if (NK(n) == N_LET && node_ref[n] < nd) {
		u32 d = node_ref[n]; og_def[d] = NA(n);
		if (og_mutptr(node_type[n])) og_aliases(NA(n), d, 128);
	}
	for (u32 i = 0; i < origin_binds.n; i++) {
		OriginBind *b = &origin_binds.v[i];
		if (b->decl >= nd) continue;
		og_def[b->decl] = b->val; og_elem[b->decl] = b->elem;
		/* an element pointer aliases no header; an if-let binding is an alias like a let */
		if (!b->elem && og_mutptr(decls.v[b->decl].type)) og_aliases(b->val, b->decl, 128);
	}
	for (u32 i = 0; i < origin_opaque.n; i++) { u32 d = origin_opaque.v[i]; og_invalidate(d); og_rebound[d] = 1; }
	for (u32 n = 0; n < nodes.n; n++) {
		/* A raw pointer embedded in another value can escape through that value. Do not
		   attempt field-sensitive alias analysis: invalidate its target header instead. */
		if (NK(n) == N_ARRAYLIT || NK(n) == N_ANONLIT) {
			for (u32 i = 0; i < NB(n); i++) {
				u32 a = extra.v[NA(n) + i];
				if (node_type[a] != T_BAD_ID && type_has_ptr(node_type[a])) og_aliases(a, NONE, 128);
			}
		}
		if (NK(n) == N_FIXEDLIT) {
			u32 rec = NB(n);
			for (u32 i = 0; i < extra.v[rec + 1]; i++) {
				u32 a = extra.v[rec + 2 + i];
				if (node_type[a] != T_BAD_ID && type_has_ptr(node_type[a])) og_aliases(a, NONE, 128);
			}
		}
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && node_aux[n] != NONE && types.v[node_type[n]].kind == TY_STRUCT) {
			for (u32 i = 0; i < types.v[node_type[n]].count; i++) {
				u32 a = extra.v[node_aux[n] + i];
				if (a != NONE && type_has_ptr(node_type[a])) og_aliases(a, NONE, 128);
			}
		}
		if (NK(n) == N_ADDR && og_mutptr(node_type[NA(n)])) {
			u32 d = og_header(NA(n)); if (d < nd) og_rebound[d] = 1;
		}
		if (NK(n) == N_SET && og_memory(node_type[NA(n)])) {
			if (NK(NA(n)) == N_IDENT && node_ref[NA(n)] < nd) og_rebound[node_ref[NA(n)]] = 1;
			og_aliases(NA(n), NONE, 128);
			if (og_mutptr(node_type[NB(n)])) og_aliases(NB(n), NONE, 128);
		} else if ((NK(n) == N_CALL || NK(n) == N_DOTCALL) && node_type[n] != T_BAD_ID) og_call_effect(n);
	}
	for (u32 i = 0; i < origin_returns.n; i++) {
		OriginReturn *r = &origin_returns.v[i];
		og_ret[nd + i + 1] = og_ret[r->fn]; og_ret[r->fn] = i + 1;
		if (og_mutptr(node_type[r->val])) og_aliases(r->val, NONE, 128);
	}
	while (og_work.n) {
		u32 d = og_work.v[--og_work.n];
		for (u32 e = og_head[d]; e; e = og_edges.v[e - 1].next) og_invalidate(og_edges.v[e - 1].from);
	}
	origin_reporting = 1;
	for (u32 i = 0; i < origin_stores.n; i++) {
		OriginStore *s = &origin_stores.v[i];
		if (!og_opaque && s->depth != NONE && og_destination(s->dest, s->depth) == (int)s->depth) continue;
		origin_made = s->made; inst_ctx = s->inst; err_site = s->site;
		check_fresh_store(s->val, s->type, s->dest, s->tok);
	}
	origin_reporting = 0; inst_ctx = NONE; err_site = NONE;
	free(og_rebound); free(og_def); free(og_head); free(og_ret); free(og_bad); free(og_state); free(og_cache);
	free(og_elem); free(og_pstate); free(og_pcache);
}
