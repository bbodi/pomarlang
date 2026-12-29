/* The compiler as a library, for an editor's language server: load a program, check it, then ask.
 *
 * One session at a time, in the compiler's own global tables: pc_load starts over. Numbers are int64 and
 * strings are { ptr, len } so a pomarlang program can call it through extern (tools/pomarc/pomarc.pmr);
 * a C program includes pomarc.h.
 * Positions are byte offsets into a file's text; a file is an index, 0 .. pc_file_count(). Ids of
 * nodes, declarations and types are valid until the next pc_load, -1 is none. A string the library
 * builds (a doc comment, a signature, a type's name, formatted text) lives until four more have been built;
 * the others (paths, names, messages) until the next pc_load. */
#include "load.h"
#include "fmt.h"
#include "pomarc.h"   /* the types that cross to a caller, and every pc_ call */

static int ready, loaded, checked;
static char root_dir[8192];
static u32 *tok_first_node, *tok_nodes;   /* per token, the nodes with that token: [tok_first_node[t], tok_first_node[t + 1]) */
static u32 *call_of;                      /* per node, the call whose callee it is */
static U32Map named_call;                 /* per N_NAMED node, the call or literal it is an argument of */
static u32 *tok_decl;                     /* per token, the declaration it names */
static U32Map tok_tparam;                 /* per token, the T in the [T] of a generic that it is or means */
static U32Map arm_head;                   /* per token, the N_TY_NAME after `as` of the match whose arm it names */
static VecU32 use_nodes;                  /* every N_USE, a block's too */
static U32Map tok_label;                  /* per token, the loop label that it is or that its break or continue means */
static u32 *tok_local;                    /* per token of a generic's body, the local or parameter that it is or means */
static U32Map tok_binder;                 /* the node that binds a generic local or a scoped body parameter */
static U32Map tok_narrow;                 /* per use of a local in if x as V or a match's arm, the type node that names V */
static U32Map tok_narrow_variant;         /* and V's name, a StrId; NONE when the type node is all there is */
static u32 *own_head;                     /* per declaration, for the local an if own arm redeclares: the local it matched */
static VecU32 found;                      /* the last list a query made: refs, scope, members, module decls */
static VEC(char) sbufs[4];                /* the strings the library built last, in turn */
static u32 sbuf_i;
#define sbuf sbufs[sbuf_i]

static PStr pstr(const char *p, size_t n) { PStr s = {p, (i64)n}; return s; }
static PStr pstr_c(const char *p) { return pstr(p, strlen(p)); }
static PStr pstr_none(void) { PStr s = {"", -1}; return s; }
static char *cstr(const u8 *p, i64 n) { char *s = xrealloc(NULL, (size_t)n + 1); memcpy(s, p, (size_t)n); s[n] = 0; return s; }
static PSpan span_none(void) { PSpan s = {-1, 0, 0}; return s; }
static PSpan tok_span(u32 t) {
	if (t == NONE || t >= toks.n) return span_none();
	PSpan s = {toks.v[t].mod, toks.v[t].off, tok_len(t)};
	return s;
}
static int is_decl(i64 d) { return d >= 0 && d < decls.n; }
/* A module discard has a slot for its initializer and no source-level name. */
static int named_decl(u32 d) {
	Decl *dd = &decls.v[d];
	return dd->name != NONE && (dd->kind != D_STATIC || !(NF(dd->node) & F_DISCARD));
}
static int is_type(i64 t) { return t > 0 && t < types.n; }

/* ---- the session ---- */

/* Install once, before set_os, overlay, load or any query. Returns false if the
 * compiler has already allocated or the span is too small. pc_reset deliberately
 * keeps this span and its live tables; the caller must not reset or free it. */
i64 pc_set_memory(u8 *memory, i64 bytes) {
	return bytes > 0 && xset_memory(memory, (size_t)bytes);
}
void pc_set_syntax_memory(u8 *memory, i64 bytes) { parse_cache_set(memory, bytes > 0 ? (size_t)bytes : 0); }
i64 pc_reused_syntax_files(void) { return parse_cache_reused(); }
i64 pc_memory_used(void) { return (i64)xmemory_used(); }
i64 pc_memory_peak(void) { return (i64)xmemory_peak(); }


void pc_set_std_dir(const u8 *p, i64 n) {
	snprintf(std_dir, sizeof std_dir, "%.*s", (int)n, (const char *)p);
	snprintf(vendor_dir, sizeof vendor_dir, "%.*s/../vendor", (int)n, (const char *)p);
	norm_path(vendor_dir);
}
void pc_set_vendor_dir(const u8 *p, i64 n) { snprintf(vendor_dir, sizeof vendor_dir, "%.*s", (int)n, (const char *)p); }
/* linux, macos, windows or wasm: the files of a module that load */
void pc_set_os(const u8 *p, i64 n) { files_os = str_of(intern((const char *)p, (u32)n)); }
/* 1: a test build, the _test files join their modules */
void pc_set_test(i64 on) { test_build = on != 0; }
/* the folder imports are found in, "" for the root file's own */
static char import_dir[8192];
void pc_set_import_dir(const u8 *p, i64 n) { snprintf(import_dir, sizeof import_dir, "%.*s", (int)n, (const char *)p); }
static int overlay_full;   /* the last overlay did not fit the compiler's memory: its file's text is not the editor's */
static jmp_buf overlay_jmp;
static const char *path_buf(const u8 *path, i64 pn, char buf[8192]) {
	size_t n = pn < 0 ? 0 : (size_t)pn < 8191 ? (size_t)pn : 8191;
	if (n) memcpy(buf, path, n);
	buf[n] = 0;
	return buf;
}
void pc_overlay(const u8 *path, i64 pn, const u8 *text, i64 tn) {
	char pbuf[8192];
	const char *p = path_buf(path, pn, pbuf);
	/* too big for the memory: the overlay goes without allocating, and pc_load says out of memory until an overlay fits again */
	if (setjmp(overlay_jmp)) { overlay_full = 1; load_overlay_drop(p); return; }
	xoom_bail = &overlay_jmp;
	load_overlay(p, (const char *)text, (u32)tn);
	xoom_bail = NULL;
	overlay_full = 0;
}
/* the text an overlay gives path; none without one */
PStr pc_overlay_text(const u8 *path, i64 pn) {
	char pbuf[8192];
	u32 len = 0;
	const char *t = load_overlay_text(path_buf(path, pn, pbuf), &len);
	return t ? pstr(t, len) : pstr_none();
}
void pc_overlay_drop(const u8 *path, i64 pn) { char pbuf[8192]; load_overlay_drop(path_buf(path, pn, pbuf)); }

static void drop_indexes(void) {
	free(tok_first_node); free(tok_nodes); free(call_of); free(tok_decl); free(tok_local);
	tok_first_node = tok_nodes = call_of = tok_decl = tok_local = NULL;
	u32map_clear(&named_call); u32map_clear(&tok_tparam); u32map_clear(&arm_head); u32map_clear(&tok_label);
	u32map_clear(&tok_binder); u32map_clear(&tok_narrow); u32map_clear(&tok_narrow_variant);
	use_nodes.n = 0;
	free(own_head); own_head = NULL;
}
void pc_reset(void) {
	check_reset(); types_reset(); parse_reset(); lex_reset(); load_reset(); diag_reset();
	drop_indexes();
	loaded = checked = 0;
	ready = 1;   /* types_reset made the fixed types */
}

/* what a recheck is compared on: the sizes of the tables, a hash of their contents, the diagnostics */
typedef struct { u32 n[12]; u64 h[6]; char *diags; } Snapshot;
static u64 h64(u64 h, u64 x) { h ^= x; h *= 1099511628211ull; return h; }
static Snapshot snapshot(void) {
	Snapshot s = {{toks.n, nums.n, nodes.n, extra.n, types.n, tfields.n, decls.n, sigs.n, mods.n, fn_order.n, test_decls.n, build_flags_asked.n}, {0}, NULL};
	u64 h = 1469598103934665603ull;
	for (u32 i = 0; i < nodes.n; i++) {
		h = h64(h, node_type[i]); h = h64(h, node_ref[i]); h = h64(h, conv_of(i)); h = h64(h, node_cfl[i]); h = h64(h, node_aux[i]);
	}
	s.h[0] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < types.n; i++) {
		Type *t = &types.v[i];
		h = h64(h, t->kind); h = h64(h, t->flags); h = h64(h, t->count); h = h64(h, t->size); h = h64(h, t->align);
		h = h64(h, t->a); h = h64(h, t->b); h = h64(h, t->fields); h = h64(h, t->decl); h = h64(h, t->name);
		h = h64(h, t->tag); h = h64(h, t->targs);
	}
	s.h[1] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < decls.n; i++) {
		Decl *d = &decls.v[i];
		h = h64(h, d->kind); h = h64(h, d->flags); h = h64(h, d->mod); h = h64(h, d->name);
		h = h64(h, d->node); h = h64(h, d->type); h = h64(h, d->aux); h = h64(h, d->aux2); h = h64(h, d->tok);
	}
	s.h[2] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < nodes.n; i++) {
		Node *n = &nodes.v[i];
		h = h64(h, n->kind); h = h64(h, n->flags); h = h64(h, n->aux); h = h64(h, n->tok); h = h64(h, n->a); h = h64(h, n->b);
	}
	for (u32 i = 0; i < extra.n; i++) h = h64(h, extra.v[i]);
	s.h[3] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < test_decls.n; i++) { h = h64(h, test_decls.v[i]); h = h64(h, decls.v[test_decls.v[i]].name); }
	s.h[4] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < build_flags_asked.n; i++) h = h64(h, build_flags_asked.v[i]);
	s.h[5] = h;
	size_t len = 1;
	for (u32 i = 0; i < diags.n; i++) len += strlen(diags.v[i].msg) + 128;
	s.diags = xcalloc(len);
	for (u32 i = 0, o = 0; i < diags.n; i++)
		o += (u32)sprintf(s.diags + o, "%u %u %u %u %u %u %lld %s\n", diags.v[i].kind, diags.v[i].file, diags.v[i].off, diags.v[i].len,
			diags.v[i].code, diags.v[i].subject, (long long)pc_diag_fix_count(i), diags.v[i].msg);
	return s;
}
static const char *snapshot_diff(Snapshot *a, Snapshot *b) {
	static const char *names[] = {"tokens", "numbers", "nodes", "extra", "types", "fields", "decls", "signatures", "modules", "functions", "test declarations", "build flags"};
	static const char *hnames[] = {"node tables", "types", "decls", "nodes", "test declarations", "build flags"};
	for (int i = 0; i < 12; i++) if (a->n[i] != b->n[i]) return names[i];
	for (int i = 0; i < 6; i++) if (a->h[i] != b->h[i]) return hnames[i];
	if (strcmp(a->diags, b->diags)) return "diagnostics";
	return NULL;
}

/* Checks the file twice in this process and reports the first table or diagnostics difference. */
PStr pc_same_process_recheck_twice(const u8 *root, i64 n) {
	parse_cache_forget();   /* compare a cold load with a warm one when the caller supplied scratch */
	pc_load(root, n); pc_check();
	Snapshot a = snapshot();
	pc_load(root, n); pc_check();
	Snapshot b = snapshot();
	const char *what = snapshot_diff(&a, &b);
	free(a.diags);
	free(b.diags);
	return what ? pstr_c(what) : pstr_none();
}

/* a pass that stopped at too many errors was in the middle of a probe or an instance: the queries that
   follow report into the list again, at the error's own place */
static void bail_settle(void) { diag_collect = 1; errors_quiet = 0; err_peeking = 0; err_site = NONE; error_hook = NULL; }

/* lex and parse the module of root (a file path) and everything it imports; the number of errors */
static int out_of_memory;
static jmp_buf oom_jmp;
/* the last load or check found the compiler's memory full: nothing is loaded */
i64 pc_out_of_memory(void) { return out_of_memory; }
/* after a jump out of a full memory: the tables are emptied, their room kept, so a smaller program still loads */
static i64 oom_stop(void) {
	diag_bail = NULL;
	out_of_memory = 1;
	pc_reset();
	return 1;
}
i64 pc_load(const u8 *root, i64 n) {
	out_of_memory = 0;
	parse_cache_begin();
	if (setjmp(oom_jmp)) return oom_stop();
	if (overlay_full) { if (ready) return oom_stop(); out_of_memory = 1; return 1; }
	xoom_bail = &oom_jmp;
	if (!ready) { types_init(); ready = 1; } else pc_reset();
	diag_collect = 1; load_lenient = 1; check_need_main = 0;
	char *file = cstr(root, n);
	if (import_dir[0]) snprintf(root_dir, sizeof root_dir, "%s", import_dir);
	else { char *d = dir_of(file); snprintf(root_dir, sizeof root_dir, "%s", d); free(d); }
	jmp_buf jb; diag_bail = &jb;
	if (!setjmp(jb) && !load_root(file)) {
		load_program(root_dir);
		loaded = 1;
	}
	diag_bail = NULL; module_tests = MODULE_TESTS_SKIP;
	bail_settle();
	xoom_bail = NULL;
	free(file);
	return n_errors;
}

/* ---- the indexes pc_check builds: what each token names ---- */

/* the token after the declaration whose [ is at lb: its head ends at a newline outside brackets, its body with them,
 * or, with a brace still open while someone types, at the next declaration */
static u32 generic_end(u32 lb) {
	int depth = 0;
	for (u32 k = lb; ; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_EOF || (toks.v[k - 1].kind == T_NL && (kind == T_FN || kind == T_STRUCT || kind == T_ENUM))) return k;
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) { if (--depth < 0) return k; }
		else if (depth == 0 && (kind == T_NL || kind == T_SEMI)) return k;
	}
}
/* can the Camel name at t be a use of a type parameter? Not mod::T nor Color.T; a variant declared or matched goes by the enum */
static int may_be_tparam(u32 t) {
	if (toks.v[t].kind == T_IDENT) {   /* a mutability parameter: *m T, &m x, m x, or an argument Pair[T, m] */
		int prev = toks.v[t - 1].kind, next = toks.v[t + 1].kind;
		return prev == T_STAR || prev == T_AMP || next == T_IDENT || next == T_TIDENT
			|| ((prev == T_COMMA || prev == T_LPAREN || prev == T_LBRACK) && (next == T_COMMA || next == T_RPAREN || next == T_RBRACK));
	}
	if (toks.v[t].kind != T_TIDENT) return 0;
	if (toks.v[t - 1].kind == T_DOT || toks.v[t - 1].kind == T_COLONCOLON) return 0;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) == N_VARIANT || NK(tok_nodes[k]) == N_ARM) return 0;
	return 1;
}
/* marks the names of a generic's [...] and what means them, by tokens: a generic nothing instantiates was never checked */
static void index_tparams(u32 node) {
	u32 rec, first, lb = NT(node) + 1;
	if (!generic_params(node, &rec, &first) || toks.v[lb].kind != T_LBRACK || u32map_get(&tok_tparam, lb + 1) != NONE) return;
	u32 rb = lb + 1;
	for (;; rb++) {
		int kind = toks.v[rb].kind;
		if (kind == T_COMMA || kind == T_OWN) continue;
		if (kind != T_IDENT && kind != T_TIDENT) break;
		if (kind == T_IDENT && toks.v[rb + 1].kind == T_TIDENT) continue;   /* plain T */
		u32map_put(&tok_tparam, rb, rb);
	}
	if (toks.v[rb].kind != T_RBRACK) return;   /* not closed yet: nothing is known to be inside */
	u32 end = generic_end(lb);
	for (u32 t = rb + 1; t < end; t++) {
		if (!may_be_tparam(t)) continue;
		for (u32 p = lb + 1; p < rb && u32map_get(&tok_tparam, t) == NONE; p++) if (u32map_get(&tok_tparam, p) == p && TOKSTR(p) == TOKSTR(t)) u32map_put(&tok_tparam, t, p);
	}
}

static u32 match_close(u32 k, u32 end);
static u32 parsed_loop_body(u32 n) {
	switch (NK(n)) {
	case N_FOR: { u32 rec = NA(n); return extra.v[rec + 2 + extra.v[rec]]; }
	case N_WHILE: return extra.v[NB(n)];
	case N_LOOP: return NA(n);
	default: return NONE;
	}
}
/* An unparsed lazy body can still contain labels, so use tokens when it has no nodes. */
static u32 loop_body(u32 kw, u32 end) {
	for (u32 k = tok_first_node[kw]; k < tok_first_node[kw + 1]; k++) {
		u32 body = parsed_loop_body(tok_nodes[k]);
		if (body < nodes.n && toks.v[NT(body)].kind == T_LBRACE) return NT(body);
	}
	int depth = 0;
	for (u32 k = kw + 1; k < end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LBRACE && depth == 0) {
			for (u32 c = match_close(k, end); c + 1 < end && toks.v[c + 1].kind == T_LBRACE; c = match_close(k, end)) k = c + 1;
			return k;
		}
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		else if ((kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) && --depth < 0) return NONE;
	}
	return NONE;
}
/* marks the labels of loops and the breaks and continues that mean them, by tokens: std's lazy bodies have no nodes.
 * In token order, so an inner loop's label of the same name has the last word. */
static void index_labels(void) {
	for (u32 l = 0; l + 2 < toks.n; l++) {
		int kw = toks.v[l + 2].kind;
		if (toks.v[l].kind != T_IDENT || toks.v[l + 1].kind != T_COLON || (kw != T_LOOP && kw != T_WHILE && kw != T_FOR)) continue;
		u32map_put(&tok_label, l, l);
		u32 end = mods.v[toks.v[l].mod].tok_end, body = loop_body(l + 2, end);
		if (body == NONE) continue;
		u32 close = match_close(body, end);
		for (u32 t = body; t < close; t++) {
			int kind = toks.v[t].kind;
			if ((kind == T_BREAK || kind == T_CONTINUE) && toks.v[t + 1].kind == T_IDENT && TOKSTR(t + 1) == TOKSTR(l)) u32map_put(&tok_label, t + 1, l);
		}
	}
}
/* The locals of a generic's body, from its parse: the scopes as the checker opens them, which nothing has done if
 * nothing instantiates it. A name's own token is its binding; names in types are never locals. */
static VecU32 in_scope;
static void walk_names(u32 n);
static void bind_local(u32 t, u32 n) { tok_local[t] = t; u32map_put(&tok_binder, t, n); vpush(in_scope, t); }
/* the narrowings in force while walking, in threes: binding token, type node, variant */
static VecU32 narrow_scope;
static void narrow_local(u32 scrut, u32 ty, StrId variant) {
	if (NK(scrut) != N_IDENT || tok_local[NT(scrut)] == NONE) return;
	vpush(narrow_scope, tok_local[NT(scrut)]); vpush(narrow_scope, ty); vpush(narrow_scope, variant);
}
static void walk_list(u32 first, u32 count) { for (u32 i = 0; i < count; i++) walk_names(extra.v[first + i]); }
static void walk_scoped(u32 n) { u32 mark = in_scope.n; walk_names(n); in_scope.n = mark; }
static void walk_names(u32 n) {
	if (n >= nodes.n) return;
	u32 mark = in_scope.n, a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_IDENT:
		/* fmt and panic of parsed sugar have no token of their own */
		if (TOKSTR(NT(n)) != a) return;
		for (u32 i = in_scope.n; i-- > 0;) if (TOKSTR(in_scope.v[i]) == a) {
			tok_local[NT(n)] = in_scope.v[i];
			for (u32 k = narrow_scope.n; k >= 3 && u32map_get(&tok_narrow, NT(n)) == NONE; k -= 3) if (narrow_scope.v[k - 3] == in_scope.v[i]) {
				u32map_put(&tok_narrow, NT(n), narrow_scope.v[k - 2]);
				u32map_put(&tok_narrow_variant, NT(n), narrow_scope.v[k - 1]);
			}
			return;
		}
		return;
	case N_BLOCK: walk_list(a, b); in_scope.n = mark; return;
	case N_LET:
		walk_names(a);
		if (!(NF(n) & F_DISCARD)) bind_local(NT(n), n);
		return;
	case N_SET: case N_INDEX: case N_BIN: walk_names(a); walk_names(b); return;
	case N_UN: case N_ADDR: case N_DEREF: case N_MARK: case N_NAMED: case N_UNSAFE: case N_ALLOC: case N_RETURN: case N_EXPRSTMT: case N_FIELDX:
		walk_names(a); return;
	case N_CAST: case N_IS: walk_names(b); return;
	case N_CALL: case N_DOTCALL: walk_names(a); walk_list(b + 1, extra.v[b]); return;
	case N_ARRAYLIT: case N_ANONLIT: walk_list(a, b); return;
	case N_FIXEDLIT: walk_list(b + 2, extra.v[b + 1]); return;
	case N_IF: walk_names(a); walk_scoped(extra.v[b]); walk_scoped(extra.v[b + 1]); return;
	case N_IFLET:
		walk_names(extra.v[a]);
		bind_local(NT(n), n);
		walk_names(extra.v[a + 4]);
		walk_names(extra.v[a + 1]);
		in_scope.n = mark;
		if (extra.v[a + 3] != NONE) bind_local(extra.v[a + 3], n);
		walk_names(extra.v[a + 2]);
		in_scope.n = mark;
		return;
	case N_IFAS: {
		u32 narrow_mark = narrow_scope.n, head = extra.v[b];
		if (AS_LET(n) != NONE) walk_names(AS_LET(n));   /* if let k = x as V: k, in scope to the end of the if */
		walk_names(a);
		narrow_local(a, head, NK(head) == N_TY_NAME && extra.v[NB(head)] > 1 ? extra.v[NB(head) + 2] : NONE);
		walk_names(extra.v[b + 3]);
		walk_scoped(extra.v[b + 1]);
		narrow_scope.n = narrow_mark;
		walk_scoped(extra.v[b + 2]);
		in_scope.n = mark;
		return;
	}
	case N_MATCH:
		if (AS_LET(n) != NONE) walk_names(AS_LET(n));
		walk_names(a);
		for (u32 i = 0; i < extra.v[b + 1]; i++) {
			u32 narrow_mark = narrow_scope.n, arm = extra.v[b + 2 + i];
			if (!NX(arm) && !(NF(arm) & F_ARMSHARED)) narrow_local(a, extra.v[b], TOKSTR(NT(arm)));
			walk_scoped(NA(arm));
			narrow_scope.n = narrow_mark;
		}
		in_scope.n = mark;
		return;
	case N_LOOP: walk_scoped(a); return;
	case N_WHILE: walk_names(a); walk_scoped(extra.v[b]); return;
	case N_FOR: {
		u32 nv = extra.v[a];
		walk_names(extra.v[a + 1 + nv]);
		for (u32 i = 0; i < nv; i++) bind_local(extra.v[a + 1 + i] & ~MUT_BIT, n);
		walk_names(extra.v[a + 2 + nv]);
		in_scope.n = mark;
		return;
	}
	case N_ORELSE:
		walk_names(a);
		if (extra.v[b + 1] != NONE) bind_local(extra.v[b + 1], n);
		walk_names(extra.v[b + 2]);
		in_scope.n = mark;
		return;
	case N_BLOCKEXPR: {
		u32 np = extra.v[a];
		for (u32 i = 0; i < np; i++) bind_local(extra.v[a + 1 + i] & ~MUT_BIT, n);
		walk_names(extra.v[a + 1 + np]);
		in_scope.n = mark;
		return;
	}
	default: return;
	}
}
static void index_locals(u32 d) {
	u32 rec = NA(decls.v[d].node), ps = extra.v[rec], np = extra.v[rec + 1];
	in_scope.n = narrow_scope.n = 0;
	for (u32 i = 0; i < np; i++) bind_local(NT(extra.v[ps + i]), extra.v[ps + i]);
	walk_names(extra.v[rec + 3]);
}

/* d, if it is the local an if own declares for its arm or else: its name is the matched local's, its token the arm's */
static void own_mark(u32 d, StrId name, u32 head) {
	if (d < decls.n && head < decls.n && decls.v[d].kind == D_LOCAL && decls.v[d].name == name && TOKSTR(decls.v[d].tok) != name) own_head[d] = head;
}

/* check what pc_load loaded, errors and all; the number of errors */
static i64 check_loaded(void);
i64 pc_check(void) {
	if (!loaded || checked) return n_errors;
	if (setjmp(oom_jmp)) return oom_stop();
	xoom_bail = &oom_jmp;
	i64 errors = check_loaded();
	xoom_bail = NULL;
	return errors;
}
static i64 check_loaded(void) {
	jmp_buf jb; diag_bail = &jb;
	if (!setjmp(jb) && !load_order()) check_program();
	diag_bail = NULL;
	bail_settle();
	checked = 1;
	sema_tables_grow();   /* checking may have stopped before the tables caught up with the nodes */
	/* the token index */
	u32 nt = toks.n, nn = nodes.n;
	tok_first_node = xcalloc(sizeof(u32) * (nt + 2));
	for (u32 i = 0; i < nn; i++) if (NT(i) < nt) tok_first_node[NT(i) + 1]++;
	for (u32 t = 0; t < nt; t++) tok_first_node[t + 1] += tok_first_node[t];
	tok_nodes = xcalloc(sizeof(u32) * (nn + 1));
	u32 *fill = xcalloc(sizeof(u32) * (nt + 1));
	for (u32 i = 0; i < nn; i++) if (NT(i) < nt) tok_nodes[tok_first_node[NT(i)] + fill[NT(i)]++] = i;
	free(fill);
	call_of = xrealloc(NULL, sizeof(u32) * (nn + 1));
	memset(call_of, 0xff, sizeof(u32) * (nn + 1));
	for (u32 i = 0; i < nn; i++) if (NK(i) == N_CALL && NA(i) < nn) call_of[NA(i)] = i;
	for (u32 i = 0; i < nn; i++) {
		u32 first, count;
		if (NK(i) == N_ANONLIT) { first = NA(i); count = NB(i); }
		else if ((NK(i) == N_CALL || NK(i) == N_DOTCALL) && NB(i) < extra.n) { first = NB(i) + 1; count = extra.v[NB(i)]; }
		else continue;
		for (u32 k = 0; k < count && first + k < extra.n; k++) {
			u32 a = extra.v[first + k];
			if (a < nn && NK(a) == N_NAMED) u32map_put(&named_call, a, i);
		}
	}
	tok_decl = xrealloc(NULL, sizeof(u32) * (nt + 1));
	memset(tok_decl, 0xff, sizeof(u32) * (nt + 1));
	for (u32 d = 0; d < decls.n; d++) if (named_decl(d) && decls.v[d].tok < nt && tok_decl[decls.v[d].tok] == NONE) tok_decl[decls.v[d].tok] = d;
	/* the instances of a generic are parsed again: they find their tokens marked */
	for (u32 i = 0; i < nn; i++) if (NK(i) == N_FN || NK(i) == N_STRUCT || NK(i) == N_ENUM) index_tparams(i);
	use_nodes.n = 0;
	for (u32 i = 0; i < nn; i++) if (NK(i) == N_USE && NT(i) < nt) vpush(use_nodes, i);
	for (u32 i = 0; i < nn; i++) {
		if (NK(i) != N_MATCH) continue;
		u32 rec = NB(i), narms = extra.v[rec + 1];
		for (u32 a = 0; a < narms; a++) {
			u32 arm = extra.v[rec + 2 + a];
			if (!NX(arm) && NT(arm) < nt && toks.v[NT(arm)].kind == T_TIDENT) u32map_put(&arm_head, NT(arm), extra.v[rec]);
		}
	}
	index_labels();
	tok_local = xrealloc(NULL, sizeof(u32) * (nt + 1));
	memset(tok_local, 0xff, sizeof(u32) * (nt + 1));
	for (u32 d = 0; d < decls.n; d++)
		if (decls.v[d].kind == D_FN && (decls.v[d].flags & DF_GENERIC) && decls.v[d].node < nn && NK(decls.v[d].node) == N_FN) index_locals(d);
	for (u32 n = 0; n < nn; n++) {
		u32 rec = NA(n);
		if (NK(n) == N_FOR || NK(n) == N_BLOCKEXPR) {
			for (u32 i = 0; i < extra.v[rec]; i++) {
				u32 token = extra.v[rec + 1 + i] & ~MUT_BIT;
				if (token < nt) u32map_put(&tok_binder, token, n);
			}
		} else if (NK(n) == N_ORELSE) {
			u32 token = extra.v[NB(n) + 1];
			if (token < nt) u32map_put(&tok_binder, token, n);
		} else if (NK(n) == N_IFLET) {
			if (NT(n) < nt) u32map_put(&tok_binder, NT(n), n);
			u32 etok = extra.v[rec + 3];
			if (etok < nt) u32map_put(&tok_binder, etok, n);
		}
	}
	own_head = xrealloc(NULL, sizeof(u32) * (decls.n + 1));
	memset(own_head, 0xff, sizeof(u32) * (decls.n + 1));
	for (u32 i = 0; i < nn; i++) {
		if ((NK(i) != N_MATCH && NK(i) != N_IFAS) || !(NF(i) & F_OWN) || NA(i) >= nn || NK(NA(i)) != N_IDENT) continue;
		u32 rec = NB(i), head = node_ref[NA(i)];
		if (NK(i) == N_IFAS) {
			own_mark(node_ref[i], NA(NA(i)), head);
			if (extra.v[rec + 2] != NONE) own_mark(node_aux[extra.v[rec + 2]], NA(NA(i)), head);
		} else for (u32 a = 0; a < extra.v[rec + 1]; a++) own_mark(node_ref[extra.v[rec + 2 + a]], NA(NA(i)), head);
	}
	return n_errors;
}

/* ---- files ---- */

i64 pc_file_count(void) { return mods.n; }
PStr pc_file_path(i64 f) { return f >= 0 && f < mods.n ? pstr_c(mods.v[f].path) : pstr_none(); }
PStr pc_file_text(i64 f) { return f >= 0 && f < mods.n ? pstr(mods.v[f].src, mods.v[f].src_len) : pstr_none(); }
/* the module a file belongs to: the index of the module's first file */
i64 pc_file_module(i64 f) { return f >= 0 && f < mods.n ? (i64)mods.v[f].unit : -1; }
i64 pc_file_find(const u8 *path, i64 n) {
	char want[8192]; snprintf(want, sizeof want, "%.*s", (int)n, (const char *)path); norm_path(want);
	for (u32 i = 0; i < mods.n; i++) {
		char p[8192]; snprintf(p, sizeof p, "%s", mods.v[i].path); norm_path(p);
		if (!strcmp(p, want)) return i;
	}
	return -1;
}
PStr pc_module_name(i64 m) { return m >= 0 && m < mods.n ? pstr_c(str_of(mods.v[m].name)) : pstr_none(); }

/* ---- diagnostics ---- */

i64 pc_diag_count(void) { return diags.n; }
PDiag pc_diag(i64 i) {
	PDiag r = {-1, 0, 0, 0};
	if (i < 0 || i >= diags.n) return r;
	Diag *d = &diags.v[i];
	r.file = d->file == NONE ? -1 : (i64)d->file; r.off = d->off; r.len = d->len; r.kind = d->kind;
	return r;
}
PStr pc_diag_msg(i64 i) { return i >= 0 && i < diags.n ? pstr_c(diags.v[i].msg) : pstr_none(); }
i64 pc_diag_code(i64 i) { return i >= 0 && i < diags.n ? diags.v[i].code : DCODE_NONE; }
PStr pc_diag_subject(i64 i) {
	return i >= 0 && i < diags.n && diags.v[i].subject != NONE ? pstr_c(str_of(diags.v[i].subject)) : pstr_none();
}
/* a diagnostic's edits are next to each other in diag_fixes, in the order they were made */
static i64 first_fix(i64 i) {
	for (u32 k = 0; k < diag_fixes.n; k++) if (diag_fixes.v[k].diag == (u32)i) return k;
	return -1;
}
i64 pc_diag_fix_count(i64 i) {
	i64 first = first_fix(i), n = 0;
	if (first < 0) return 0;
	while (first + n < diag_fixes.n && diag_fixes.v[first + n].diag == (u32)i) n++;
	return n;
}
PFix pc_diag_fix(i64 i, i64 k) {
	PFix r = {0, 0, {"", -1}};
	if (k < 0 || k >= pc_diag_fix_count(i)) return r;
	DiagFix *f = &diag_fixes.v[first_fix(i) + k];
	r.off = f->off; r.len = f->len; r.text = pstr_c(f->text);
	return r;
}

/* ---- a place in a file ---- */

/* the token at off in file f: the one off is in, or the one that ends at off (the cursor after a name) */
static u32 tok_at(i64 f, i64 off) {
	if (f < 0 || f >= mods.n) return NONE;
	u32 lo = mods.v[f].tok_first, hi = mods.v[f].tok_end;
	if (lo >= hi) return NONE;
	if (toks.v[lo].off > off) return NONE;
	while (hi - lo > 1) { u32 mid = (lo + hi) / 2; if (toks.v[mid].off <= off) lo = mid; else hi = mid; }
	u32 len = tok_len(lo);
	if (off < toks.v[lo].off + len || (len && off == toks.v[lo].off + len)) return lo;
	return NONE;
}

/* a name at the top of module m, or of the prelude when m is the module doing the naming */
static u32 name_in(u32 m, StrId name, int prelude) {
	u32 d = module_lookup(m, name);
	if (d != NONE) return d;
	for (u32 i = 0; prelude && i < PRE_COUNT; i++) {
		u32 pm = prelude_modules[i].mod;
		if (pm != NONE && (d = module_lookup(pm, name)) != NONE) return d;
	}
	return NONE;
}

static u32 lookup_source_type(u32 t, StrId qual, StrId name);
static u32 arm_error(u32 t);
/* the declaration a node stands for, or NONE: a name, a call, a dot-call, a builtin's std declaration, the error an arm names */
static u32 node_decl(u32 n) {
	if (n >= nodes.n) return NONE;
	if (NK(n) == N_ARM) return u32map_get(&arm_head, NT(n)) != NONE ? arm_error(NT(n)) : NONE;
	if (node_cfl[n] & C_BUILTIN) return builtin_decl_of_call(n);
	u32 r = node_ref[n];
	if (r < decls.n && !(node_cfl[n] & C_FNCALL) && named_decl(r)) return r;
	if (NK(n) == N_CALL && NX(n) == CALL_FIELDS) {   /* Point.with_fields: the struct it builds */
		TypeId t = NA(n) < nodes.n ? node_type[NA(n)] : TYPE_BAD;
		if (t != TYPE_BAD && t < types.n && types.v[t].decl != NONE) return types.v[t].decl;
		u32 ref = NA(n);
		return ref < nodes.n && NK(ref) == N_TYPEREF && NA(ref) < nodes.n ? node_decl(NA(ref)) : NONE;
	}
	if (call_of && call_of[n] != NONE) { u32 d = node_decl(call_of[n]); if (d != NONE) return d; }
	if (NK(n) == N_TYPEREF && NA(n) < nodes.n) return node_decl(NA(n));
	if (NK(n) == N_TY_NAME) {
		TypeId t = node_type[n];
		if (t != TYPE_BAD && t < types.n && types.v[t].decl != NONE && !(types.v[t].flags & TF_VARIANT)) return types.v[t].decl;
		return lookup_source_type(NT(n), NA(n), extra.v[NB(n) + 1]);
	}
	return NONE;
}

/* the field a field access names: its index in tfields, or NONE */
static u32 node_field(u32 n) {
	if (n >= nodes.n || NK(n) != N_FIELDX || NA(n) >= nodes.n) return NONE;
	TypeId t = node_type[NA(n)];
	while (t < types.n && TK(t) == TY_PTR) t = types.v[t].a;
	if (t == TYPE_BAD || t >= types.n) return NONE;
	StrId name = TOKSTR(NT(n));
	for (u32 i = 0; i < types.v[t].count; i++) if (tfields.v[types.v[t].fields + i].name == name) return types.v[t].fields + i;
	return NONE;
}

static int node_score(u32 n) {
	int s = 0;
	if (node_decl(n) != NONE || node_field(n) != NONE) s += 4;
	if (node_type[n] != TYPE_BAD) s += 2;
	return s;
}

/* the node at off: of the nodes on that token, the one that resolves to the most */
i64 pc_node_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	/* a type parameter's nodes hold what one instance gave it, which is not what the name means; an arm goes by its match */
	if (t == NONE || u32map_get(&tok_tparam, t) != NONE || u32map_get(&arm_head, t) != NONE) return -1;
	u32 best = NONE; int bs = -1;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		int s = node_score(n);
		if (s > bs) { bs = s; best = n; }
	}
	return best == NONE ? -1 : (i64)best;
}
/* the bracket that the ) or ] at token close closes; NONE when the file has none */
static u32 open_of(u32 close, u32 first) {
	int depth = 0;
	for (u32 i = close; ; i--) {
		int kind = toks.v[i].kind;
		if (kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) depth++;
		else if ((kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) && --depth == 0) return i;
		if (i == first) return NONE;
	}
}
static u32 node_on(u32 t, int kind, int other) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) == kind || NK(tok_nodes[k]) == other) return tok_nodes[k];
	return NONE;
}
/* whether node m holds node n as an operand: the expression kinds whose a or b is a node, and a call's arguments */
static int holds(u32 m, u32 n) {
	switch (NK(m)) {
	case N_BIN: case N_INDEX: return NA(m) == n || NB(m) == n;
	case N_UN: case N_ADDR: case N_DEREF: case N_MARK: case N_FIELDX: case N_NAMED: case N_UNSAFE: case N_ALLOC: case N_ORELSE:
		return NA(m) == n;
	case N_CAST: case N_IS: return NB(m) == n;
	case N_IF: return NA(m) == n || extra.v[NB(m)] == n || extra.v[NB(m) + 1] == n;
	case N_IFLET: return extra.v[NA(m)] == n || extra.v[NA(m) + 1] == n || extra.v[NA(m) + 2] == n;
	case N_IFAS: return NA(m) == n || extra.v[NB(m) + 1] == n || extra.v[NB(m) + 2] == n;
	case N_MATCH: return NA(m) == n;   /* its arms are N_ARMs, which no expression between the parentheses holds */
	case N_CALL: case N_DOTCALL:
		if (NA(m) == n) return 1;
		for (u32 k = 0; NB(m) < extra.n && k < extra.v[NB(m)] && NB(m) + 1 + k < extra.n; k++) if (extra.v[NB(m) + 1 + k] == n) return 1;
		return 0;
	}
	return 0;
}
/* the expression a ( at open and its ) at close hold, which has no node of its own: the first typed node between
   them that no other node between them holds */
static u32 paren_root(u32 open, u32 close) {
	for (u32 t = open + 1; t < close; t++)
		for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
			u32 n = tok_nodes[k];
			if (node_type[n] == TYPE_BAD || !is_type(node_type[n])) continue;
			int held = 0;
			for (u32 u = open + 1; u < close && !held; u++)
				for (u32 j = tok_first_node[u]; j < tok_first_node[u + 1] && !held; j++) held = holds(tok_nodes[j], n);
			if (!held) return n;
		}
	return NONE;
}
/* the call or index whose ) or ] is the token at off: f(x), v.f(x), f[T](x), xs[i], or what parentheses hold, (own x);
   -1 for none */
i64 pc_closed_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	if (t == NONE || (toks.v[t].kind != T_RPAREN && toks.v[t].kind != T_RBRACK)) return -1;
	u32 first = mods.v[f].tok_first, open = open_of(t, first);
	if (open == NONE) return -1;
	u32 n = node_on(open, N_CALL, N_INDEX);   /* a call sits on its (, an index on its [ */
	if (n == NONE && open > first && toks.v[open].kind == T_LPAREN) {
		u32 before = open - 1;
		if (toks.v[before].kind == T_RBRACK) {   /* f[T](x) sits on the [ of its type arguments, v.f[T](x) on the f */
			u32 targs = open_of(before, first);
			if (targs == NONE) return -1;
			n = node_on(targs, N_CALL, N_CALL);
			if (n == NONE && targs > first) n = node_on(targs - 1, N_DOTCALL, N_DOTCALL);
		} else n = node_on(before, N_DOTCALL, N_DOTCALL);   /* v.f(x) sits on the f */
	}
	if (n == NONE && toks.v[open].kind == T_LPAREN) n = paren_root(open, t);   /* (own x) */
	return n == NONE ? -1 : (i64)n;
}
/* the token at off, for a name with no node (a declaration's name): its span */
PSpan pc_token_at(i64 f, i64 off) { return tok_span(tok_at(f, off)); }

i64 pc_node_kind(i64 n) { return n >= 0 && n < nodes.n ? NK(n) : -1; }
PSpan pc_node_span(i64 n) { return n >= 0 && n < nodes.n ? tok_span(NT(n)) : span_none(); }
i64 pc_node_type(i64 n) { return n >= 0 && n < nodes.n && node_type[n] != TYPE_BAD && node_type[n] < types.n ? (i64)node_type[n] : -1; }
i64 pc_node_decl(i64 n) {
	if (n < 0 || n >= nodes.n) return -1;
	u32 d = node_decl((u32)n);
	if (d == NONE && tok_decl && NT(n) < toks.n) d = tok_decl[NT(n)];   /* the name in a declaration */
	return d == NONE ? -1 : (i64)d;
}
/* where the thing at a node is defined: a declaration's name, a field's name */
PSpan pc_node_def(i64 n) {
	if (n < 0 || n >= nodes.n) return span_none();
	u32 fi = node_field((u32)n);
	if (fi != NONE) return tok_span(tfields.v[fi].tok);
	i64 d = pc_node_decl(n);
	return d >= 0 ? tok_span(decls.v[d].tok) : span_none();
}
static u32 enclosing_brace(u32 t, u32 first);
static u32 match_close(u32 k, u32 end);
/* the pub type name a use in scope at token t brings; NONE if none does, or two do. A use in a block lasts to the end of it */
static u32 use_type_at(u32 t, u32 unit, StrId name) {
	u32 r = NONE;
	for (u32 k = 0; k < use_nodes.n; k++) {
		u32 n = use_nodes.v[k], u = NT(n);
		Module *m = &mods.v[toks.v[u].mod];
		if (m->unit != unit) continue;
		u32 b = enclosing_brace(u, m->tok_first);
		if (b != NONE && (t < u || toks.v[t].mod != toks.v[u].mod || match_close(b, m->tok_end) < t)) continue;
		for (u32 i = 0; i < NB(n); i++) {
			u32 used = qual_module(unit, TOKSTR(extra.v[NA(n) + i]));
			u32 d = used == NONE ? NONE : module_lookup(used, name);
			if (d == NONE || decls.v[d].kind != D_TYPE || !(decls.v[d].flags & DF_PUB)) continue;
			if (r != NONE && r != d) return NONE;
			r = d;
		}
	}
	return r;
}
/* A source type that was never instantiated can still name a declaration. */
static u32 lookup_source_type(u32 t, StrId qual, StrId name) {
	u32 unit = mods.v[toks.v[t].mod].unit;
	if (qual != NONE) {
		u32 mod = qual_module(unit, qual);
		return mod == NONE ? NONE : module_lookup(mod, name);
	}
	u32 d = module_lookup(unit, name);
	if (d != NONE) return d;
	d = use_type_at(t, unit, name);
	return d != NONE ? d : prelude_type_decl(name);
}
/* The declaration of the type named at q, in q.Green or mod::q.{: the checker's answer, else by name as the checker looks.
 * NONE for a type parameter: it is another type in each instance. */
static u32 type_named_at(u32 q) {
	if (u32map_get(&tok_tparam, q) != NONE) return NONE;
	for (u32 k = tok_first_node[q]; k < tok_first_node[q + 1]; k++) {
		u32 n = tok_nodes[k];
		if (NK(n) == N_TY_NAME && node_ref[n] != NONE) return node_ref[n];
		TypeId ty = node_type[n];
		if (ty != TYPE_BAD && ty < types.n && types.v[ty].decl != NONE) return types.v[ty].decl;
	}
	StrId qual = q >= 2 && toks.v[q - 1].kind == T_COLONCOLON && toks.v[q - 2].kind == T_IDENT ? TOKSTR(q - 2) : NONE;
	return lookup_source_type(q, qual, TOKSTR(q));
}
/* the variant that one checked instance of a match arm means; NONE if it has none */
static u32 arm_instance_variant(u32 arm) {
	TypeId vt = node_type[arm];
	if (vt == TYPE_BAD || vt >= types.n || !(types.v[vt].flags & TF_VARIANT)) return NONE;
	return tfields.v[types.v[types.v[vt].a].fields + types.v[vt].b].tok;
}
/* the variant the arm at t means in the instances that checked it; *mixed when they differ, as x as T.{ can */
static u32 arm_checked(u32 t, int *mixed) {
	u32 r = NONE;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		u32 v = NK(n) == N_ARM ? arm_instance_variant(n) : NONE;
		if (v == NONE) continue;
		if (r != NONE && r != v) *mixed = 1;
		r = v;
	}
	return r;
}
/* the error called name in the error set d, however deep */
static u32 error_in_set(u32 d, StrId name, int depth) {
	if (depth > 16 || decls.v[d].kind != D_TYPE || decls.v[d].node >= nodes.n) return NONE;
	u32 n = decls.v[d].node;
	if (NK(n) == N_ERROR) return decls.v[d].name == name ? d : NONE;
	if (NK(n) != N_ERRSET) return NONE;
	for (u32 i = 0; i < NB(n); i++) {
		u32 m = node_decl(extra.v[NA(n) + i]);
		u32 r = m == NONE ? NONE : error_in_set(m, name, depth + 1);
		if (r != NONE) return r;
	}
	return NONE;
}
/* the declaration of the error the arm at t names, in a match on an error set; else NONE */
static u32 arm_error(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		TypeId vt = node_type[tok_nodes[k]];
		if (NK(tok_nodes[k]) == N_ARM && vt != TYPE_BAD && vt < types.n && (types.v[vt].flags & TF_ERROR) && types.v[vt].decl != NONE) return types.v[vt].decl;
	}
	u32 d = type_named_at(NT(u32map_get(&arm_head, t)));
	return d == NONE ? NONE : error_in_set(d, TOKSTR(t), 0);
}
static int declares_variant(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) == N_VARIANT) return 1;
	return 0;
}
/* The name token where the variant at t is declared, for t in Color.Green, mod::Color.Green, a match's arm or the enum
 * itself; else NONE. A variant has no node or declaration, so this goes by the enum's: it works where checking never reached. */
static u32 variant_tok(u32 t) {
	if (declares_variant(t)) return t;
	u32 q;
	if (u32map_get(&arm_head, t) != NONE) {
		int mixed = 0;
		u32 v = arm_checked(t, &mixed);
		if (mixed) return NONE;
		if (v != NONE) return v;
		q = NT(u32map_get(&arm_head, t));
	} else if (t >= 2 && toks.v[t].kind == T_TIDENT && toks.v[t - 1].kind == T_DOT && toks.v[t - 2].kind == T_TIDENT &&
			(t == 2 || toks.v[t - 3].kind != T_DOT))
		q = t - 2;
	else return NONE;
	u32 d = type_named_at(q);
	if (d == NONE || decls.v[d].kind != D_TYPE || decls.v[d].node >= nodes.n || NK(decls.v[d].node) != N_ENUM) return NONE;
	u32 n = decls.v[d].node;
	for (u32 i = 0; i < NB(n); i++) {
		u32 v = extra.v[NA(n) + i];
		if (TOKSTR(NT(v)) == TOKSTR(t)) return NT(v);
	}
	return NONE;
}
PSpan pc_variant_at(i64 f, i64 off) {
	if (!checked) return span_none();
	u32 t = tok_at(f, off);
	return t == NONE ? span_none() : tok_span(variant_tok(t));
}
/* the module the qualifier at off names, an import's or the prelude's: mem:: has no import to ask */
i64 pc_module_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	if (t == NONE || toks.v[t].kind != T_IDENT || t + 1 >= toks.n || toks.v[t + 1].kind != T_COLONCOLON) return -1;
	u32 m = qual_module(mods.v[f].unit, TOKSTR(t));
	return m == NONE ? -1 : (i64)m;
}
/* ---- the name in f(x = 1) and Point(x = 1) ---- */

static Sig *decl_sig(i64 d);
typedef struct { u32 tok; TypeId type; } Named;   /* the name token it stands for, its type (NONE: not known) */
static Named named_none(void) { Named r = {NONE, NONE}; return r; }
static int node_score(u32 n);
static u32 member_as_written(u32 t, int method);
static u32 free_name(u32 t);
static u32 tparam_owner(u32 p);

/* in a list of N_FIELD nodes in extra: the name token of the field called name */
static u32 field_in_list(u32 first, u32 count, StrId name) {
	for (u32 i = 0; i < count; i++) if (TOKSTR(NT(extra.v[first + i])) == name) return NT(extra.v[first + i]);
	return NONE;
}
/* the field called name of a type as written, for one no check instantiated: the variant's if one is named */
static u32 field_as_written(u32 d, StrId variant, StrId name) {
	if (decls.v[d].kind != D_TYPE || decls.v[d].node >= nodes.n) return NONE;
	u32 n = decls.v[d].node;
	if ((NK(n) == N_STRUCT || NK(n) == N_ERROR) && variant == NONE) return field_in_list(NA(n), NB(n), name);
	if (NK(n) != N_ENUM || variant == NONE) return NONE;
	for (u32 i = 0; i < NB(n); i++) {
		u32 v = extra.v[NA(n) + i];
		if (TOKSTR(NT(v)) != variant) continue;
		if (NF(v) & F_HASFIELDS) return field_in_list(NB(v), NX(v), name);
		/* Arr: Array[Value] has one field, value, whose place is the variant's name: the checker has it so too */
		if (NA(v) != NONE && !strcmp(str_of(name), "value")) return NT(v);
	}
	return NONE;
}
/* the parameter called name of a function, from its source: extern, builtin and generic ones have no D_PARAM to ask */
static Named param_of(u32 d, StrId name) {
	Decl *dd = &decls.v[d];
	if ((dd->kind != D_FN && dd->kind != D_EXTERN) || dd->node >= nodes.n) return named_none();
	if (NK(dd->node) != N_FN && NK(dd->node) != N_EXTERN) return named_none();
	u32 rec = NA(dd->node), ps = extra.v[rec], np = extra.v[rec + 1];
	u32 tok = field_in_list(ps, np, name);
	if (tok == NONE) return named_none();
	Named r = {tok, NONE};
	Sig *s = decl_sig(d);
	if (s && !(dd->flags & DF_GENERIC))
		for (u32 i = 0; i < s->np; i++)
			if (sparams.v[s->pstart + i].name == name && is_type(sparams.v[s->pstart + i].type)) r.type = sparams.v[s->pstart + i].type;
	return r;
}
/* the fn Type.name a call Type.name(...) names; NONE for any other call */
static u32 type_call_callee(u32 call) {
	if (call >= nodes.n || NK(call) != N_DOTCALL || NA(call) >= nodes.n || NK(NA(call)) != N_TYPEREF) return NONE;
	u32 ty = NA(NA(call));
	u32 td = ty < nodes.n && NK(ty) == N_TY_NAME ? node_decl(ty) : NONE;
	if (td == NONE) return NONE;
	return module_lookup(decls.v[td].mod, type_fn_name(decls.v[td].name, TOKSTR(NT(call))));
}
/* The function an unchecked call names, by its callee: not a.f(), whose a has no type, nor a name two prelude modules declare */
static u32 callee_as_written(u32 call) {
	if (NK(call) == N_DOTCALL) return type_call_callee(call);
	if (NK(call) != N_CALL || NA(call) >= nodes.n) return NONE;
	u32 c = NA(call), unit = mods.v[toks.v[NT(call)].mod].unit;
	if (NK(c) == N_QUAL) {
		u32 m = qual_module(unit, NA(c));
		return m == NONE ? NONE : module_lookup(m, NB(c));
	}
	if (NK(c) != N_IDENT) return NONE;
	u32 own = module_lookup(unit, NA(c));
	if (own != NONE) return own;
	u32 found_d = NONE;
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 pm = prelude_modules[i].mod;
		u32 d = pm == NONE ? NONE : module_lookup(pm, NA(c));
		if (d == NONE) continue;
		if (decls.v[d].kind == D_FN && NX(decls.v[d].node) == FN_DECL) continue;
		if (found_d != NONE) return NONE;
		found_d = d;
	}
	return found_d;
}
/* what the N_NAMED node a names: a field of the type built, or a parameter of the function called */
static Named named_target(u32 a) {
	u32 call = u32map_get(&named_call, a);
	if (call == NONE) return named_none();
	StrId name = TOKSTR(NT(a));
	TypeId t = node_type[call];
	int checked_type = t != TYPE_BAD && t < types.n;
	/* Point(1, extra = 2) with a function as its ref calls the type's constructor: extra is a parameter */
	int builds = NK(call) == N_ANONLIT || (NK(call) == N_CALL && NK(NA(call)) == N_TYPEREF && !(node_ref[call] < decls.n));
	if (builds) {
		if (checked_type) for (u32 i = 0; i < types.v[t].count; i++) {
			TField *f = &tfields.v[types.v[t].fields + i];
			if (f->name == name) { Named r = {f->tok, f->type}; return r; }
		}
		if (NK(call) == N_ANONLIT) { Named r = {NT(a), NONE}; return r; }   /* its own name is the declaration */
		u32 ty = NA(NA(call));
		if (ty >= nodes.n || NK(ty) != N_TY_NAME) return named_none();
		u32 d = node_decl(ty);
		if (d == NONE) return named_none();
		u32 rec = NB(ty);
		Named r = {field_as_written(d, extra.v[rec] > 1 ? extra.v[rec + 2] : NONE, name), NONE};
		return r;
	}
	u32 d = node_decl(call);
	if (NK(call) == N_CALL && node_ref[NA(call)] < decls.n) {
		u32 written = node_ref[NA(call)];
		if (decls.v[written].kind == D_FN && NX(decls.v[written].node) == FN_DECL) d = written;
	}
	if (d == NONE && NK(call) == N_CALL) d = node_decl(NA(call));
	if (d == NONE && !checked_type && !(node_cfl[call] & (C_BUILTIN | C_FNCALL | C_BLOCKCALL))) d = callee_as_written(call);
	return d == NONE ? named_none() : param_of(d, name);
}
/* is token t the x of x = 1 in an argument list? #library's options and [N]T(fill = x) have no node, let a, b = 1 others */
static int named_looks(u32 t) {
	if (toks.v[t].kind != T_IDENT || t == 0 || t + 1 >= toks.n || toks.v[t + 1].kind != T_EQ) return 0;
	int before = toks.v[t - 1].kind;
	if (before != T_LPAREN && before != T_COMMA && before != T_NL) return 0;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) != N_NAMED) return 0;
	return 1;
}
/* is token t the name of a field, or of a parameter no check declared? In *fn(Foo) the N_PARAM's token is the type's */
static int declares_itself(u32 t) {
	if (tok_decl[t] != NONE) return 0;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		if (NK(n) == N_FIELD || (NK(n) == N_PARAM && NX(n) != 1)) return 1;
	}
	return 0;
}
/* no check said anything about the name at t */
static int unanswered(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (node_score(tok_nodes[k])) return 0;
	return 1;
}

/* ---- types as written: the type of a value no check reached ---- */
/* type argument i of the N_TY_NAME ty; NONE without one */
static u32 type_arg(u32 ty, u32 i) {
	u32 rec = NB(ty), names = extra.v[rec];
	return i < extra.v[rec + 1 + names] ? extra.v[rec + 2 + names + i] : NONE;
}
static u32 through_pointers(u32 ty) {
	while (ty < nodes.n && NK(ty) == N_TY_PTR) ty = NA(ty);
	return ty;
}
/* is ty named name, and is that a #builtin struct of std's rather than some type of the same name? */
static int names_builtin(u32 ty, const char *name) {
	if (ty >= nodes.n || NK(ty) != N_TY_NAME || strcmp(str_of(extra.v[NB(ty) + 1]), name)) return 0;
	u32 d = node_decl(ty);
	return d != NONE && decls.v[d].kind == D_TYPE && decls.v[d].node < nodes.n && NK(decls.v[d].node) == N_STRUCT && NX(decls.v[d].node) == 1;
}
/* is ty Maybe, which the checker knows by name and no module declares? */
static int names_checkers(u32 ty, const char *name) {
	return ty < nodes.n && NK(ty) == N_TY_NAME && NA(ty) == NONE && !strcmp(str_of(extra.v[NB(ty) + 1]), name) && node_decl(ty) == NONE;
}
/* T of ?T, T | E and Maybe[T] */
static u32 ok_type(u32 ty) {
	ty = through_pointers(ty);
	if (ty >= nodes.n) return NONE;
	if (NK(ty) == N_TY_OPT || NK(ty) == N_TY_RESULT) return NA(ty);
	return names_checkers(ty, "Maybe") ? type_arg(ty, 0) : NONE;
}
/* E of T | E */
static u32 error_type(u32 ty) {
	ty = through_pointers(ty);
	if (ty >= nodes.n) return NONE;
	return NK(ty) == N_TY_RESULT ? NB(ty) : NONE;
}
/* T of [N]T, Array[T] and Slice[T] */
static u32 element_type(u32 ty) {
	ty = through_pointers(ty);
	if (ty >= nodes.n) return NONE;
	if (NK(ty) == N_TY_FIXED) return NA(ty);
	return names_builtin(ty, "Array") || names_builtin(ty, "Slice") ? type_arg(ty, 0) : NONE;
}
/* what a for over a value of type ty gives variable i of nv, as check_for has it: of two over an array, the first is the index */
static u32 loop_variable_type(u32 ty, u32 i, u32 nv) {
	ty = through_pointers(ty);
	if (names_builtin(ty, "Map")) return i < 2 ? type_arg(ty, i) : NONE;
	return i == nv - 1 && nv <= 2 ? element_type(ty) : NONE;
}
/* The type a value has as written, where no check gave it one, in any form: a local's annotation or what it was set to, the as
 * that narrows it, the ?T, T | E or array a binding unpacks, a global, a field, T(...), or the result a function's header spells.
 * Its type node, with the variant it is narrowed to in *variant; NONE for anything else. */
static u32 written_type(u32 n, u32 *variant) {
	static int depth;   /* let A = f(B) and let B = f(A) are wrong, and still get asked about */
	while (n < nodes.n && (NK(n) == N_MARK || NK(n) == N_ADDR || NK(n) == N_DEREF || NK(n) == N_UNSAFE || NK(n) == N_ALLOC)) n = NA(n);
	if (n >= nodes.n || depth > 64) return NONE;
	depth++;
	u32 ty = NONE, callee = NONE, unused = NONE;
	switch (NK(n)) {
	case N_TYPEREF: case N_CAST: ty = NA(n); break;
	case N_IDENT: {
		if (TOKSTR(NT(n)) != NA(n)) break;
		u32 b = tok_local[NT(n)];
		if (b == NONE) {
			u32 d = free_name(NT(n));
			if (d != NONE && decls.v[d].kind == D_STATIC) ty = NB(decls.v[d].node) != NONE ? NB(decls.v[d].node) : written_type(NA(decls.v[d].node), variant);
			break;
		}
		if (u32map_get(&tok_narrow, NT(n)) != NONE) { ty = u32map_get(&tok_narrow, NT(n)); *variant = u32map_get(&tok_narrow_variant, NT(n)); break; }
		u32 x = u32map_get(&tok_binder, b);
		if (x >= nodes.n) break;
		if (NK(x) == N_PARAM) ty = NA(x);
		else if (NK(x) == N_LET) ty = NB(x) != NONE ? NB(x) : written_type(NA(x), variant);
		else if (NK(x) == N_IFLET) {
			u32 from = written_type(extra.v[NA(x)], &unused);
			ty = b == NT(x) ? ok_type(from) : error_type(from);
		} else if (NK(x) == N_ORELSE) ty = error_type(written_type(NA(x), &unused));
		else if (NK(x) == N_FOR) {
			u32 rec = NA(x), nv = extra.v[rec], iter = extra.v[rec + 1 + nv];
			/* a call may be a user's #block iterator: its variables are that block's */
			if (NK(iter) == N_CALL || NK(iter) == N_DOTCALL) break;
			u32 from = written_type(iter, &unused);
			for (u32 i = 0; i < nv; i++) if ((extra.v[rec + 1 + i] & ~MUT_BIT) == b) ty = loop_variable_type(from, i, nv);
		}
		break;
	}
	case N_FIELDX: {
		u32 f = member_as_written(NT(n), 0);
		for (u32 k = f == NONE ? 0 : tok_first_node[f]; f != NONE && k < tok_first_node[f + 1]; k++)
			if (NK(tok_nodes[k]) == N_FIELD || NK(tok_nodes[k]) == N_VARIANT) { ty = NA(tok_nodes[k]); break; }
		break;
	}
	case N_INDEX: ty = element_type(written_type(NA(n), &unused)); break;
	case N_ORELSE: ty = ok_type(written_type(NA(n), &unused)); break;
	case N_BLOCKEXPR: {   /* { ...; x }: its last expression, as check_block_value has it */
		u32 last = extra.v[NA(n)] ? NONE : extra.v[NA(n) + 1];
		if (last < nodes.n && NK(last) == N_BLOCK) last = NB(last) ? extra.v[NA(last) + NB(last) - 1] : NONE;
		if (last < nodes.n && NK(last) == N_EXPRSTMT) last = NA(last);
		ty = written_type(last, variant);
		break;
	}
	case N_DOTCALL:
		/* a checked Type.name(...) is answered, so member_as_written passes it by */
		callee = type_call_callee(n);
		if (callee == NONE) callee = member_as_written(NT(n), 1);
		break;
	case N_CALL:
		if (NA(n) >= nodes.n) break;
		if (NK(NA(n)) == N_TYPEREF) ty = NA(NA(n));
		else if (NK(NA(n)) == N_IDENT && tok_local[NT(NA(n))] == NONE && TOKSTR(NT(NA(n))) == NA(NA(n))) callee = free_name(NT(NA(n)));
		else if (NK(NA(n)) == N_QUAL) {
			u32 m = qual_module(mods.v[toks.v[NT(n)].mod].unit, NA(NA(n)));
			u32 d = m == NONE ? NONE : module_lookup(m, NB(NA(n)));
			if (d != NONE) callee = d;
		}
		break;
	default: break;
	}
	depth--;
	if (callee != NONE && decls.v[callee].node < nodes.n && (decls.v[callee].kind == D_FN || decls.v[callee].kind == D_EXTERN))
		ty = extra.v[NA(decls.v[callee].node) + 2];
	return ty;
}
/* written_type for a value whose members can be looked up: its N_TY_NAME node, behind any pointers. NONE for a type
 * parameter, which is no type known here. */
static u32 type_as_written(u32 n, u32 *variant) {
	u32 ty = through_pointers(written_type(n, variant));
	if (ty >= nodes.n || NK(ty) != N_TY_NAME || u32map_get(&tok_tparam, NT(ty)) != NONE) return NONE;
	return ty;
}
/* the function called name that a value of the type declared by td reaches from the module of t, as a dot-call finds one
   (lookup_fn_for_dot in src/check/calls.c) */
static u32 member_receiver(u32 t);
static u32 function_of_type(u32 t, u32 td) {
	StrId name = TOKSTR(t);
	u32 recv = member_receiver(t);
	if (recv < nodes.n && NK(recv) == N_TYPEREF) {
		u32 d = module_lookup(decls.v[td].mod, type_fn_name(decls.v[td].name, name));
		if (d != NONE) return d;
	}
	return declared_method(mods.v[toks.v[t].mod].unit, td, name);
}
/* what stands before the dot of a v.x no check reached; NONE for any other token */
static u32 member_receiver(u32 t) {
	if (t == 0 || toks.v[t - 1].kind != T_DOT || !unanswered(t)) return NONE;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++)
		if (NK(tok_nodes[k]) == N_FIELDX || NK(tok_nodes[k]) == N_DOTCALL) return NA(tok_nodes[k]);
	return NONE;
}
static int is_called(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) == N_DOTCALL) return 1;
	return 0;
}
/* The field or, with method set, the function the x of v.x means where no check reached, by v's type as written.
 * NONE when that is not known: nothing else says what x is. */
static u32 member_as_written(u32 t, int method) {
	u32 recv = member_receiver(t), variant = NONE;
	u32 ty = recv == NONE ? NONE : type_as_written(recv, &variant);
	u32 td = ty == NONE ? NONE : node_decl(ty);
	if (td == NONE) return NONE;
	if (variant == NONE && extra.v[NB(ty)] > 1) variant = extra.v[NB(ty) + 2];
	if (!method) return field_as_written(td, variant, TOKSTR(t));
	/* v.len with no call is never the function len */
	return !is_called(t) || field_as_written(td, NONE, TOKSTR(t)) != NONE ? NONE : function_of_type(t, td);
}
/* The T of the generic around the x of v.x when v is written as that T: a member with no one declaration. NONE for any other.
 * The T of Box[T], on the field of a Box[int], is not this generic's and says nothing here. */
static u32 tparam_of_receiver(u32 t) {
	u32 recv = member_receiver(t), variant = NONE;
	u32 ty = recv == NONE ? NONE : through_pointers(written_type(recv, &variant));
	if (ty >= nodes.n || NK(ty) != N_TY_NAME || u32map_get(&tok_tparam, NT(ty)) == NONE) return NONE;
	u32 p = u32map_get(&tok_tparam, NT(ty));
	return p < t && t < generic_end(tparam_owner(p) + 1) ? p : NONE;
}
/* is the x of v.x, where no check reached, the len or ptr of a slice as written? Nothing declares those two */
static int slice_field_as_written(u32 t) {
	u32 recv = member_receiver(t), variant = NONE;
	const char *name = str_of(TOKSTR(t));
	if (recv == NONE || is_called(t) || (strcmp(name, "len") && strcmp(name, "ptr"))) return 0;
	return names_builtin(type_as_written(recv, &variant), "Slice");
}
/* what the name at t stands for, among the nodes on it, one per instance of a generic: a concrete type wins */
static Named named_at(u32 t) {
	Named best = named_none();
	if (u32map_get(&tok_label, t) != NONE) { Named r = {u32map_get(&tok_label, t), NONE}; return r; }
	if (u32map_get(&tok_tparam, t) != NONE) { Named r = {u32map_get(&tok_tparam, t), NONE}; return r; }
	/* an instance's check gave it a declaration: pc_decl_at answers then */
	if (tok_local[t] != NONE && tok_decl[tok_local[t]] == NONE) { Named r = {tok_local[t], NONE}; return r; }
	if (declares_itself(t)) { Named r = {t, NONE}; return r; }
	u32 written = member_as_written(t, 0);
	if (written != NONE) { Named r = {written, NONE}; return r; }
	if (!named_looks(t)) return best;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		Named r = named_target(tok_nodes[k]);
		if (r.tok != NONE && (best.tok == NONE || (best.type == NONE && r.type != NONE))) best = r;
	}
	return best;
}
PSpan pc_named_at(i64 f, i64 off) {
	if (!checked) return span_none();
	u32 t = tok_at(f, off);
	return t == NONE ? span_none() : tok_span(named_at(t).tok);
}
/* the name token of the variant, field, or parameter with no D_PARAM, that t names; else NONE: pc_decl_at answers for the rest */
static u32 name_key(u32 t) {
	u32 v = variant_tok(t);
	if (v != NONE) return v;
	Named r = named_at(t);
	if (r.tok != NONE) return tok_decl[r.tok] != NONE ? NONE : r.tok;
	if (tok_decl[t] != NONE) return NONE;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 fi = node_field(tok_nodes[k]);
		if (fi != NONE) return tfields.v[fi].tok;
	}
	return NONE;
}
/* the variant, field or parameter named at off, as a token for pc_name_refs; -1 for anything else */
i64 pc_name_key(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	u32 key = t == NONE ? NONE : name_key(t);
	/* a variant's implicit value has no name of its own to follow */
	return key == NONE || TOKSTR(key) != TOKSTR(t) ? -1 : (i64)key;
}

/* ---- the declaration a name stands for ---- */
/* int and the like, and Nothing, Never and Maybe, which the checker knows by name. Not a variant, a T or a mod::Result. */
static int is_builtin_type(u32 t) {
	if (toks.v[t].kind >= T_INT_T && toks.v[t].kind <= T_BOOL_T) return 1;
	if (t == 0 || !may_be_tparam(t) || u32map_get(&tok_tparam, t) != NONE || tok_decl[t] != NONE) return 0;
	const char *name = str_of(TOKSTR(t));
	if (strcmp(name, "Nothing") && strcmp(name, "Never") && strcmp(name, "Maybe")) return 0;
	return name_in(mods.v[toks.v[t].mod].unit, TOKSTR(t), 1) == NONE;
}
/* is the option or value at t in the brackets of a directive that reads its own words? */
static int in_library_directive(u32 t) {
	u32 first = mods.v[toks.v[t].mod].tok_first;
	for (u32 k = t; k-- > first;) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN) {
			if (k == first || toks.v[k - 1].kind != T_DIRECTIVE) return 0;
			const char *d = str_of(TOKSTR(k - 1));
			return !strcmp(d, "#library") || !strcmp(d, "#framework") || !strcmp(d, "#c_source") || !strcmp(d, "#js_source");
		}
		if (kind != T_IDENT && kind != T_STR && kind != T_COMMA && kind != T_EQ && kind != T_NL) return 0;
	}
	return 0;
}
/* is the ( at lp the one after the T of [N]T? Back over T to the ], which must not end an index: a[0] * Foo(fill = 1) */
static int after_fixed_type(u32 lp) {
	u32 first = mods.v[toks.v[lp].mod].tok_first, k = lp;
	int named = 0, depth = 0;
	while (k > first) {
		int kind = toks.v[--k].kind;
		if (kind == T_RBRACK && named) break;
		if (kind == T_RBRACK) {   /* T's own arguments: [3]Pair[int, int](fill = x) */
			u32 at = k;
			for (depth = 1; depth > 0 && k > first;) { kind = toks.v[--k].kind; if (kind == T_RBRACK) depth++; else if (kind == T_LBRACK) depth--; }
			if (k > first && toks.v[k - 1].kind == T_TIDENT) continue;
			k = at; break;
		}
		if (kind != T_TIDENT && !(kind >= T_INT_T && kind <= T_BOOL_T) && kind != T_DOT && kind != T_COLONCOLON && kind != T_STAR &&
			kind != T_MUT && kind != T_QUESTION && !(kind == T_IDENT && toks.v[k + 1].kind == T_COLONCOLON)) return 0;
		named = 1;
	}
	if (!named) return 0;
	/* back over [2][3] to what stands before it */
	while (k > first && toks.v[k].kind == T_RBRACK) {
		for (depth = 1; depth > 0 && k > first;) { int kind = toks.v[--k].kind; if (kind == T_RBRACK) depth++; else if (kind == T_LBRACK) depth--; }
		if (k > first) k--;
	}
	int kind = toks.v[k].kind;
	return kind != T_IDENT && kind != T_TIDENT && kind != T_RPAREN && kind != T_STR && !(kind >= T_INT_T && kind <= T_BOOL_T);
}
static int discard_token(u32 t) {
	if (!tok_first_node || !t || toks.v[t - 1].kind != T_LET) return 0;
	u32 n = node_on(t, N_LET, N_STATIC);
	return n != NONE && (NF(n) & F_DISCARD);
}
/* what a word the parser reads itself means; NULL for any other token */
static const char *parser_word(u32 t) {
	if (toks.v[t].kind != T_IDENT || t == 0 || t + 1 >= toks.n) return NULL;
	if (discard_token(t)) return "evaluates and discards the initializer";
	const char *name = str_of(TOKSTR(t));
	int before = toks.v[t - 1].kind, after = toks.v[t + 1].kind;
	if ((before == T_LBRACK || before == T_COMMA) && after == T_TIDENT && !strcmp(name, "plain")) return "a type parameter accepting copyable types";
	if (before == T_LPAREN && after == T_EQ && !strcmp(name, "fill") && after_fixed_type(t - 1)) return "the value every element starts with";
	/* ro in a type list, Pair[T, ro] or f[T, ro](...): what a mutability parameter is bound to, next to mut */
	if ((before == T_COMMA || before == T_LPAREN || before == T_LBRACK) && (after == T_COMMA || after == T_RPAREN || after == T_RBRACK) && !strcmp(name, "ro"))
		return "read-only, a mutability argument: *m T is *T here";
	if (before == T_EQ && t >= 2 && toks.v[t - 2].kind == T_IDENT && !strcmp(str_of(TOKSTR(t - 2)), "only") && in_library_directive(t))
		return "the OS this applies to";
	if (before != T_COMMA || after != T_EQ || !in_library_directive(t)) return NULL;
	if (!strcmp(name, "only")) return "the OS this applies to";
	if (!strcmp(name, "include")) return "a folder of C headers, from this file's";
	if (!strcmp(name, "define")) return "a macro for the C compiler";
	if (!strcmp(name, "linux") || !strcmp(name, "android") || !strcmp(name, "macos") || !strcmp(name, "windows")) return "the library's name on this OS";
	return NULL;
}
static u32 match_close(u32 k, u32 end);
static u32 enclosing_brace(u32 t, u32 first);
/* is the use at node u in force at token t? A use at the top is for the whole module, one in a block to that block's end */
static int use_reaches(u32 u, u32 t) {
	u32 ut = NT(u);
	Module *m = &mods.v[toks.v[ut].mod];
	u32 open = enclosing_brace(ut, m->tok_first);
	if (open == NONE) return m->unit == mods.v[toks.v[t].mod].unit;
	return toks.v[t].mod == toks.v[ut].mod && t > ut && t <= match_close(open, m->tok_end);
}
/* Of the functions a bare call at t could mean, the one its first argument's type as written picks, as a check picks */
static u32 picked_by_argument(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 call = call_of[tok_nodes[k]];
		if (NK(tok_nodes[k]) != N_IDENT || call == NONE || extra.v[NB(call)] == 0) continue;
		u32 variant = NONE, ty = type_as_written(extra.v[NB(call) + 1], &variant);
		u32 td = ty == NONE ? NONE : node_decl(ty);
		return td == NONE ? NONE : function_of_type(t, td);
	}
	return NONE;
}
/* The declaration a bare name no check reached means. Candidates a check would choose between by the first argument's
 * type, a function here and the prelude's, or two prelude modules', take that type or are no answer. */
static u32 free_name(u32 t) {
	StrId name = TOKSTR(t);
	u32 unit = mods.v[toks.v[t].mod].unit, only = NONE;
	u32 own = module_lookup(unit, name);
	if (own != NONE && decls.v[own].kind != D_FN && decls.v[own].kind != D_EXTERN) return own;
	if (own != NONE) only = own;
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 pm = prelude_modules[i].mod;
		u32 d = pm == NONE ? NONE : module_lookup(pm, name);
		if (d == NONE || d == only || (decls.v[d].kind == D_FN && NX(decls.v[d].node) == FN_DECL) || !(decls.v[d].flags & DF_PUB)) continue;
		if (only != NONE) return picked_by_argument(t);
		only = d;
	}
	if (own != NONE) return only;
	for (u32 i = 0; i < use_nodes.n; i++) {
		u32 u = use_nodes.v[i];
		if (!use_reaches(u, t)) continue;
		for (u32 k = 0; k < NB(u); k++) {
			u32 m = qual_module(unit, TOKSTR(extra.v[NA(u) + k]));
			u32 d = m == NONE ? NONE : module_lookup(m, name);
			if (d == NONE || d == only || !(decls.v[d].flags & DF_PUB) || decls.v[d].kind == D_IMPORT) continue;
			if (only != NONE) return picked_by_argument(t);
			only = d;
		}
	}
	return only;
}
/* the declaration the name at off stands for: a declaration's own name, a use of one, a module
   qualifier (its import), a type name */
i64 pc_decl_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	if (t == NONE) return -1;
	if (u32map_get(&arm_head, t) != NONE) {   /* not tok_decl: the local of an if own x as is declared at its arm */
		u32 e = arm_error(t);
		return e == NONE ? -1 : (i64)e;
	}
	if (tok_decl[t] != NONE) return tok_decl[t];
	if (is_builtin_type(t) || parser_word(t)) return -1;
	/* a break's word is a label, whatever else has that name */
	if (t > 0 && (toks.v[t - 1].kind == T_BREAK || toks.v[t - 1].kind == T_CONTINUE)) return -1;
	if (variant_tok(t) != NONE) return -1;   /* or Shape.Box would be taken for a struct Box */
	if (named_looks(t)) {   /* or Point(x = 1) would be taken for a function x */
		Named r = named_at(t);
		return r.tok != NONE && tok_decl[r.tok] != NONE ? (i64)tok_decl[r.tok] : -1;
	}
	if (name_key(t) != NONE) return -1;
	i64 n = pc_node_at(f, off);
	if (n >= 0) { i64 d = pc_node_decl(n); if (d >= 0) return d; }
	int k = toks.v[t].kind;
	if (k != T_IDENT && k != T_TIDENT) return -1;
	u32 unit = mods.v[f].unit;
	if (k == T_IDENT && t + 1 < toks.n && toks.v[t + 1].kind == T_COLONCOLON) {   /* mod::name */
		u32 d = module_lookup(unit, TOKSTR(t));
		return d == NONE ? -1 : (i64)d;
	}
	if (t > 0 && toks.v[t - 1].kind == T_DOT) { u32 d = member_as_written(t, 1); return d == NONE ? -1 : (i64)d; }
	if (t > 1 && toks.v[t - 1].kind == T_COLONCOLON) {   /* not this module's name of the same spelling */
		u32 m = qual_module(unit, TOKSTR(t - 2));
		u32 d = m == NONE ? NONE : module_lookup(m, TOKSTR(t));
		return d == NONE ? -1 : (i64)d;
	}
	if (tok_local[t] != NONE) return tok_decl[tok_local[t]] == NONE ? -1 : (i64)tok_decl[tok_local[t]];
	u32 d = k == T_IDENT ? free_name(t) : type_named_at(t);
	return d == NONE ? -1 : (i64)d;
}

/* ---- types ---- */

i64 pc_type_count(void) { return types.n; }
i64 pc_type_kind(i64 t) { return is_type(t) ? TK(t) : -1; }
i64 pc_type_decl(i64 t) { return is_type(t) && types.v[t].decl != NONE ? (i64)types.v[t].decl : -1; }
/* what a pointer points to, the inner type of ?T, an array's element, the ok type of a result: types.a */
i64 pc_type_is_mut_pointer(i64 t) { return is_type(t) && TK(t) == TY_PTR && types.v[t].b; }
i64 pc_type_inner(i64 t) { return is_type(t) && types.v[t].a != NONE && types.v[t].a < types.n ? (i64)types.v[t].a : -1; }
static TypeId deref(i64 t) { while (is_type(t) && TK(t) == TY_PTR) t = types.v[t].a; return is_type(t) ? (TypeId)t : NONE; }
/* the type a check gave what stands before the dot of the member at off, behind pointers; -1 for none */
i64 pc_receiver_type(i64 f, i64 off) {
	u32 t = checked ? tok_at(f, off) : NONE;
	if (t == NONE) return -1;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		if ((NK(n) != N_FIELDX && NK(n) != N_DOTCALL) || NA(n) >= nodes.n) continue;
		TypeId b = deref(node_type[NA(n)]);
		if (b != NONE && b != TYPE_BAD) return b;
	}
	return -1;
}
/* fields of a struct (through pointers, as a dot reads them), variants of an enum */
i64 pc_type_field_count(i64 t) { TypeId b = deref(t); return b == NONE ? 0 : types.v[b].count; }
static TField *field(i64 t, i64 i) { TypeId b = deref(t); return b != NONE && i >= 0 && i < types.v[b].count ? &tfields.v[types.v[b].fields + i] : NULL; }
PStr pc_type_field_name(i64 t, i64 i) { TField *f = field(t, i); return f ? pstr_c(str_of(f->name)) : pstr_none(); }
i64 pc_type_field_type(i64 t, i64 i) { TField *f = field(t, i); return f && is_type(f->type) ? (i64)f->type : -1; }
PSpan pc_type_field_span(i64 t, i64 i) { TField *f = field(t, i); return f ? tok_span(f->tok) : span_none(); }
i64 pc_type_field_private(i64 t, i64 i) { TField *f = field(t, i); return f ? f->priv : 0; }

/* ---- declarations ---- */

i64 pc_decl_count(void) { return decls.n; }
i64 pc_decl_kind(i64 d) { return is_decl(d) ? decls.v[d].kind : -1; }   /* D_FN, D_EXTERN, D_TYPE, D_STATIC, D_IMPORT, D_LOCAL, D_PARAM, D_BLOCKPARAM */
i64 pc_decl_flags(i64 d) { return is_decl(d) ? decls.v[d].flags : 0; }  /* DF_PUB = 1, DF_MUT = 2, DF_GENERIC = 256, DF_INSTANCE = 512 ... */
PStr pc_decl_name(i64 d) {
	if (!is_decl(d) || !named_decl((u32)d)) return pstr_none();
	StrId name = decls.v[d].name;
	return pstr(str_of(name), str_len(name));
}
i64 pc_decl_module(i64 d) { return is_decl(d) && decls.v[d].mod < mods.n ? (i64)decls.v[d].mod : -1; }
PSpan pc_decl_span(i64 d) { return is_decl(d) ? tok_span(decls.v[d].tok) : span_none(); }
i64 pc_decl_type(i64 d) { return is_decl(d) && is_type(decls.v[d].type) ? (i64)decls.v[d].type : -1; }
/* an import's module */
i64 pc_decl_import(i64 d) { return is_decl(d) && decls.v[d].kind == D_IMPORT && decls.v[d].aux < mods.n ? (i64)decls.v[d].aux : -1; }
static Sig *decl_sig(i64 d) {
	if (!is_decl(d) || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN) || decls.v[d].aux >= sigs.n) return NULL;
	return &sigs.v[decls.v[d].aux];
}
/* the N_PARAM nodes of a function's header as written, *count of them; NONE for no N_FN */
static u32 written_params(u32 d, u32 *count) {
	u32 n = decls.v[d].node;
	if (decls.v[d].kind != D_FN || n >= nodes.n || NK(n) != N_FN) return NONE;
	*count = extra.v[NA(n) + 1];
	return extra.v[NA(n)];
}
/* a function's parameters, from its header for a generic one; its parameter types and result once its signature is
   resolved (not for a generic one: -1) */
i64 pc_decl_param_count(i64 d) {
	Sig *s = decl_sig(d);
	if (s && !(decls.v[d].flags & DF_GENERIC)) return s->np;
	u32 count = 0;
	return is_decl(d) && written_params((u32)d, &count) != NONE ? (i64)count : -1;
}
PStr pc_decl_param_name(i64 d, i64 i) {
	Sig *s = decl_sig(d);
	if (s && !(decls.v[d].flags & DF_GENERIC)) return i >= 0 && i < s->np ? pstr_c(str_of(sparams.v[s->pstart + i].name)) : pstr_none();
	u32 count = 0, first = is_decl(d) ? written_params((u32)d, &count) : NONE;
	return first != NONE && i >= 0 && i < count ? pstr_c(str_of(TOKSTR(NT(extra.v[first + i])))) : pstr_none();
}
/* whether a function's parameter has a default, so a call may leave it out: 1 or 0 */
i64 pc_decl_param_default(i64 d, i64 i) {
	Sig *s = decl_sig(d);
	if (s && !(decls.v[d].flags & DF_GENERIC)) return i >= 0 && i < s->np && sparams.v[s->pstart + i].def != NONE;
	u32 count = 0, first = is_decl(d) ? written_params((u32)d, &count) : NONE;
	return first != NONE && i >= 0 && i < count && NB(extra.v[first + i]) != NONE;
}
i64 pc_decl_param_type(i64 d, i64 i) {
	Sig *s = decl_sig(d);
	return s && i >= 0 && i < s->np && is_type(sparams.v[s->pstart + i].type) ? (i64)sparams.v[s->pstart + i].type : -1;
}
i64 pc_decl_ret(i64 d) { Sig *s = decl_sig(d); return s && is_type(s->ret) ? (i64)s->ret : -1; }

/* ---- the top-level declaration around a place ---- */

static int top_level_kind(int kind) { return kind == D_FN || kind == D_EXTERN || kind == D_TYPE || kind == D_STATIC || kind == D_IMPORT; }
/* The next top-level item of a file from token k on, *first to *last: a declaration's header through its closing
 * brace. An item ends at a newline or ; outside brackets, as a statement does. The token after it; NONE past the last. */
static u32 next_item(Module *m, u32 k, u32 *first, u32 *last) {
	while (k < m->tok_end && (toks.v[k].kind == T_NL || toks.v[k].kind == T_SEMI)) k++;
	if (k >= m->tok_end || toks.v[k].kind == T_EOF) return NONE;
	*first = k;
	int depth = 0;
	for (; k < m->tok_end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_EOF || (depth == 0 && (kind == T_NL || kind == T_SEMI))) break;
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		else if ((kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) && depth > 0) depth--;
	}
	*last = k - 1;
	return k;
}
static PSpan item_span(u32 first, u32 last) {
	PSpan s = {toks.v[first].mod, toks.v[first].off, toks.v[last].off + tok_len(last) - toks.v[first].off};
	return s;
}
/* the whole of a top-level declaration, from its header through its closing brace; file -1 for a local or parameter */
PSpan pc_decl_extent(i64 d) {
	if (!is_decl(d) || !top_level_kind(decls.v[d].kind) || decls.v[d].tok >= toks.n) return span_none();
	u32 t = decls.v[d].tok, first, last;
	Module *m = &mods.v[toks.v[t].mod];
	for (u32 k = m->tok_first; (k = next_item(m, k, &first, &last)) != NONE; )
		if (t >= first && t <= last) return item_span(first, last);
	return span_none();
}
/* The top-level declaration whose extent holds off in file f: a function (including fn Type.name), a type, a
 * global, an import. -1 between declarations, and before a check. */
i64 pc_enclosing(i64 f, i64 off) {
	if (!checked || f < 0 || f >= mods.n) return -1;
	Module *m = &mods.v[f];
	u32 first, last;
	for (u32 k = m->tok_first; (k = next_item(m, k, &first, &last)) != NONE; ) {
		if (off < toks.v[first].off) return -1;   /* the items come in order: off is before this one, after the last */
		if (off >= toks.v[last].off + tok_len(last)) continue;
		for (u32 d = 0; d < decls.n; d++) {   /* the first declared: an instance shares its generic's name token */
			Decl *dd = &decls.v[d];
			if (top_level_kind(dd->kind) && !(dd->flags & DF_INSTANCE) && dd->tok >= first && dd->tok <= last && named_decl(d)) return d;
		}
		return -1;
	}
	return -1;
}

static void sb_reset(void) { sbuf_i = (sbuf_i + 1) % 4; sbuf.n = 0; }
static void sb_add(const char *s, size_t n) { vgrow(sbuf, (u32)n + 1); memcpy(sbuf.v + sbuf.n, s, n); sbuf.n += (u32)n; sbuf.v[sbuf.n] = 0; }
static PStr sb_str(void) { if (!sbuf.v) sb_add("", 0); return pstr(sbuf.v, sbuf.n); }

/* the comment lines right above the line of off, without their // */
PStr pc_doc_above(i64 f, i64 off) {
	sb_reset();
	if (f < 0 || f >= mods.n || off < 0 || off > mods.v[f].src_len) return sb_str();
	const char *s = mods.v[f].src;
	i64 ls = off;
	while (ls > 0 && s[ls - 1] != '\n') ls--;
	i64 first = ls;   /* the first comment line found going up */
	while (first > 0) {
		i64 e = first - 1, b = e;   /* the line above: [b, e) */
		while (b > 0 && s[b - 1] != '\n') b--;
		i64 k = b;
		while (k < e && (s[k] == ' ' || s[k] == '\t')) k++;
		if (k + 1 >= e || s[k] != '/' || s[k + 1] != '/') break;
		first = b;
	}
	for (i64 p = first; p < ls;) {
		i64 e = p; while (e < ls && s[e] != '\n') e++;
		i64 k = p; while (k < e && (s[k] == ' ' || s[k] == '\t')) k++;
		k += 2; if (k < e && s[k] == ' ') k++;
		if (sbuf.n) sb_add("\n", 1);
		sb_add(s + k, (size_t)(e - k));
		p = e + 1;
	}
	return sb_str();
}
PStr pc_decl_doc(i64 d) {
	if (!is_decl(d) || decls.v[d].tok >= toks.n) { sb_reset(); return sb_str(); }
	Tok t = toks.v[decls.v[d].tok];
	return pc_doc_above(t.mod, t.off);
}
/* the node of the enum that declares the variant named at token t */
static u32 enum_of_variant(u32 t) {
	for (u32 d = 0; d < decls.n; d++) {
		u32 n = decls.v[d].node;
		if (decls.v[d].kind != D_TYPE || n >= nodes.n || NK(n) != N_ENUM) continue;
		for (u32 i = 0; i < NB(n); i++) if (NT(extra.v[NA(n) + i]) == t) return n;
	}
	return NONE;
}
/* how the variant at off reads: Value.Num: Str, Key.Left; "" for no variant */
PStr pc_variant_text(i64 f, i64 off) {
	sb_reset();
	u32 t = checked ? tok_at(f, off) : NONE;
	u32 v = t == NONE ? NONE : variant_tok(t);
	if (v == NONE) return sb_str();
	u32 en = enum_of_variant(v);
	if (en != NONE) { const char *name = str_of(TOKSTR(NT(en))); sb_add(name, strlen(name)); sb_add(".", 1); }
	/* its source, to the comma or line end outside brackets */
	u32 k = v;
	for (int depth = 0; ; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) { if (--depth < 0) break; }
		else if (kind == T_EOF || (depth == 0 && (kind == T_COMMA || kind == T_NL))) break;
	}
	u32 b = toks.v[v].off, e = toks.v[k - 1].off + tok_len(k - 1);
	sb_add(mods.v[toks.v[v].mod].src + b, e - b);
	return sb_str();
}
/* the name at t as its field or parameter reads, "x: int"; the source's "x: T" where no instance says */
static void sb_name_and_type(u32 t, u32 tok, TypeId type) {
	const char *name = str_of(TOKSTR(t));
	sb_add(name, strlen(name));
	if (is_type(type)) { const char *ts = type_str(type); sb_add(": ", 2); sb_add(ts, strlen(ts)); return; }
	u32 k = tok + 1;
	for (int depth = 0; ; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) { if (--depth < 0) break; }
		else if (kind == T_EOF || (depth == 0 && (kind == T_COMMA || kind == T_NL || kind == T_EQ))) break;
	}
	/* from the type on: a column of aligned fields keeps its spaces to itself */
	if (k <= tok + 2 || toks.v[tok + 1].kind != T_COLON) return;
	u32 b = toks.v[tok + 2].off, e = toks.v[k - 1].off + tok_len(k - 1);
	sb_add(": ", 2);
	sb_add(mods.v[toks.v[tok].mod].src + b, e - b);
}
/* the name of the generic whose [...] holds the type parameter at p */
static u32 tparam_owner(u32 p) {
	u32 first = mods.v[toks.v[p].mod].tok_first;
	while (p > first && toks.v[p].kind != T_LBRACK) p--;
	return p > first ? p - 1 : first;
}
/* how the name at off reads, as its parameter or field: "x: int", or as a type parameter: "type parameter T of first"; "" for none */
PStr pc_named_text(i64 f, i64 off) {
	sb_reset();
	u32 t = checked ? tok_at(f, off) : NONE;
	Named r = t == NONE ? named_none() : named_at(t);
	if (r.tok == NONE) return sb_str();
	if (u32map_get(&tok_label, t) != NONE) { const char *name = str_of(TOKSTR(t)); sb_add("label ", 6); sb_add(name, strlen(name)); return sb_str(); }
	if (u32map_get(&tok_tparam, t) == NONE) {
		/* a parameter reads as written; a generic's other locals as a checked local does, with no type to show */
		if (tok_local[t] == r.tok && !declares_itself(r.tok)) {
			const char *pre = r.tok > 0 && toks.v[r.tok - 1].kind == T_MUT ? "let mut " : "let ";
			sb_add(pre, strlen(pre));
		}
		sb_name_and_type(t, r.tok, r.type);
		return sb_str();
	}
	const char *name = str_of(TOKSTR(t)), *owner = str_of(TOKSTR(tparam_owner(r.tok)));
	if (toks.v[r.tok].kind == T_IDENT) sb_add("mutability parameter ", 21); else sb_add("type parameter ", 15);   /* [T, m]: m is mut or ro per instance */
	sb_add(name, strlen(name)); sb_add(" of ", 4); sb_add(owner, strlen(owner));
	return sb_str();
}

/* how a word the language keeps for itself reads: "builtin type Nothing", "fill: ..."; "" for anything else. It has no declaration. */
PStr pc_own_word(i64 f, i64 off) {
	sb_reset();
	u32 t = checked ? tok_at(f, off) : NONE;
	if (t == NONE) return sb_str();
	const char *src = mods.v[f].src + toks.v[t].off, *means = NULL;
	u32 tparam = tparam_of_receiver(t);
	if (tparam != NONE) {
		const char *of = str_of(TOKSTR(tparam));
		sb_add(src, tok_len(t)); sb_add(": a member of ", 14); sb_add(of, strlen(of)); sb_add(", known per instance", 20);
		return sb_str();
	}
	if (slice_field_as_written(t)) {
		const char *reads = src[0] == 'l' ? "len: int" : "ptr: the address of the first element";
		sb_add(reads, strlen(reads));
		return sb_str();
	}
	if (is_builtin_type(t)) sb_add("builtin type ", 13);
	else if (!(means = parser_word(t))) return sb_str();
	sb_add(src, tok_len(t));
	if (means) { sb_add(": ", 2); sb_add(means, strlen(means)); }
	return sb_str();
}

/* how a declaration reads: a function's or a type's header as written, a local's name and type */
PStr pc_decl_signature(i64 d) {
	sb_reset();
	if (!is_decl(d) || decls.v[d].tok >= toks.n) return sb_str();
	Decl *dd = &decls.v[d];
	if (dd->kind == D_LOCAL || dd->kind == D_PARAM || dd->kind == D_BLOCKPARAM) {
		const char *pre = dd->kind == D_LOCAL ? ((dd->flags & DF_MUT) ? "let mut " : "let ") : "";
		sb_add(pre, strlen(pre));
		sb_add(str_of(dd->name), str_len(dd->name));
		if (is_type(dd->type)) { sb_add(": ", 2); const char *ts = type_str(dd->type); sb_add(ts, strlen(ts)); }
		return sb_str();
	}
	/* the source from the start of the name's line to the body's { or the end of the line, outside brackets */
	u32 t = dd->tok;
	Module *m = &mods.v[toks.v[t].mod];
	u32 b = toks.v[t].off;
	while (b > 0 && m->src[b - 1] != '\n') b--;
	u32 e = m->src_len;
	int depth = 0;
	for (u32 k = t; k < m->tok_end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN || kind == T_LBRACK) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
		else if (depth <= 0 && (kind == T_LBRACE || kind == T_NL || kind == T_EOF)) { e = toks.v[k].off; break; }
	}
	while (e > b && (m->src[e - 1] == ' ' || m->src[e - 1] == '\t' || m->src[e - 1] == '\r' || m->src[e - 1] == '\n')) e--;
	sb_add(m->src + b, e - b);
	return sb_str();
}

/* ---- lists: each query fills one list, read with pc_found_count and pc_found ---- */

i64 pc_found_count(void) { return found.n; }
i64 pc_found(i64 i) { return i >= 0 && i < found.n ? (i64)found.v[i] : -1; }

/* the declarations at the top of a module (all its files): functions, types, globals, imports */
i64 pc_module_decls(i64 m) {
	found.n = 0;
	if (m < 0 || m >= mods.n) return 0;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->mod != m || (dd->flags & DF_INSTANCE) || !named_decl(d)) continue;
		if (dd->kind == D_FN || dd->kind == D_EXTERN || dd->kind == D_TYPE || dd->kind == D_STATIC || dd->kind == D_IMPORT) vpush(found, d);
	}
	return found.n;
}
/* the prelude modules, whose names every module sees: str, array, map, string, core */
i64 pc_prelude_modules(void) {
	found.n = 0;
	for (u32 i = 0; i < PRE_COUNT; i++)
		if (prelude_modules[i].mod != NONE) vpush(found, prelude_modules[i].mod);
	return found.n;
}

static void found_add(u32 t) {
	for (u32 i = 0; i < found.n; i++) if (found.v[i] == t) return;
	vpush(found, t);
}
/* adds the named arguments that stand for the name token key, and field accesses when fields is set */
static void refs_by_name(u32 key, int fields) {
	StrId name = TOKSTR(key);
	for (u32 n = 0; n < nodes.n; n++) {
		/* the checker's own code for a type's JSON is at the field's place, and no name in the source */
		if (TOKSTR(NT(n)) != name || toks.v[NT(n)].pad) continue;
		if (NK(n) == N_NAMED && named_target(n).tok == key) found_add(NT(n));
		else if (fields && NK(n) == N_FIELDX) {
			u32 fi = node_field(n);
			if (fi != NONE ? tfields.v[fi].tok == key : member_as_written(NT(n), 0) == key) found_add(NT(n));
		}
	}
}
/* adds the uses of a generic's local, which a check may not have reached */
static void refs_of_local(u32 key) {
	Module *m = &mods.v[toks.v[key].mod];
	for (u32 t = m->tok_first; t < m->tok_end; t++) if (tok_local[t] == key) found_add(t);
}
/* adds the uses of the constant d no node_ref holds: the checker reads an array's [SIZE] on its own, and may never reach a generic's body */
static void refs_of_constant(u32 d) {
	for (u32 n = 0; n < nodes.n; n++) {
		u32 t = NT(n);
		if ((NK(n) != N_IDENT && NK(n) != N_QUAL) || t >= toks.n || TOKSTR(t) != decls.v[d].name) continue;
		if (pc_decl_at(toks.v[t].mod, toks.v[t].off) == (i64)d) found_add(t);
	}
}
/* every place that names the same declaration as d, its own name first: a generic's instances and a
   local seen again in an instance or an inline expansion count as d, since they share its name token */
static u32 own_root(u32 d) {
	while (d < decls.n && own_head[d] != NONE) d = own_head[d];
	return d;
}
/* the local an if own redeclares is the local it matched, to anyone naming it */
i64 pc_decl_root(i64 d) { return !checked || !is_decl(d) ? d : (i64)own_root((u32)d); }
i64 pc_refs(i64 d) {
	found.n = 0;
	if (!checked || !is_decl(d)) return 0;
	d = own_root((u32)d);
	u32 key = decls.v[d].tok;
	if (key >= toks.n) return 0;
	vpush(found, key);
	int builtin = (decls.v[d].flags & DF_BUILTIN) != 0;
	for (u32 n = 0; n < nodes.n; n++) {
		/* the std declaration of a builtin call costs a search: only for a builtin's references */
		if ((node_cfl[n] & C_BUILTIN) && (!builtin || node_ref[n] != decls.v[d].aux2)) continue;
		u32 r = node_decl(n);
		if (r == NONE || decls.v[own_root(r)].tok != key || NT(n) == key) continue;
		/* a call's node and its callee's carry the same name: keep the name's token */
		u32 t = NK(n) == N_CALL && NA(n) < nodes.n ? NT(NA(n)) : NT(n);
		/* the if of an if own x as holds the arm's local: no name of x */
		if (decls.v[r].hook != NONE && (toks.v[t].pad || (NK(n) == N_CALL && node_ref[NA(n)] == decls.v[r].hook))) continue;
		if (own_head[r] != NONE && TOKSTR(t) != decls.v[r].name) continue;
		/* the T of fn f[T] is not the type an instance gave it, nor a top-level T */
		if (u32map_get(&tok_tparam, t) != NONE) continue;
		int dup = 0;
		for (u32 i = 0; i < found.n && !dup; i++) dup = found.v[i] == t;
		if (!dup) vpush(found, t);
	}
	if (decls.v[d].kind == D_PARAM) refs_by_name(key, 0);
	if (decls.v[d].kind == D_STATIC) refs_of_constant((u32)d);
	if (tok_local[key] == key) refs_of_local(key);
	/* a name no check reached, in a generic nothing instantiates, goes by what the name means there */
	int kind = decls.v[d].kind;
	if (kind == D_FN || kind == D_EXTERN || kind == D_TYPE || kind == D_STATIC) {
		for (u32 t = 0; t < toks.n; t++) {
			if ((toks.v[t].kind != T_IDENT && toks.v[t].kind != T_TIDENT) || toks.v[t].pad || TOKSTR(t) != TOKSTR(key) || t == key || !unanswered(t)) continue;
			if (pc_decl_at(toks.v[t].mod, toks.v[t].off) == d) found_add(t);
		}
	}
	return found.n;
}
/* every place that names the variant, field or parameter at token key, its own name first */
i64 pc_name_refs(i64 key) {
	found.n = 0;
	if (!checked || key < 0 || key >= toks.n) return 0;
	vpush(found, (u32)key);
	if (u32map_get(&tok_label, key) == (u32)key) {
		Module *m = &mods.v[toks.v[key].mod];
		for (u32 t = key + 1; t < m->tok_end; t++) if (u32map_get(&tok_label, t) == (u32)key) vpush(found, t);
		return found.n;
	}
	if (u32map_get(&tok_tparam, key) == (u32)key) {
		Module *m = &mods.v[toks.v[key].mod];
		for (u32 t = m->tok_first; t < m->tok_end; t++) if (t != (u32)key && u32map_get(&tok_tparam, t) == (u32)key) vpush(found, t);
		return found.n;
	}
	if (declares_variant((u32)key)) {
		for (u32 t = 0; t < toks.n; t++)
			if (t != (u32)key && toks.v[t].kind == T_TIDENT && TOKSTR(t) == TOKSTR(key) && variant_tok(t) == (u32)key) vpush(found, t);
		return found.n;
	}
	if (tok_local[key] == (u32)key) refs_of_local((u32)key);
	refs_by_name((u32)key, 1);
	return found.n;
}

/* ---- rename: why a new name would not do ---- */

/* a type the checker knows by name, which no module may declare (is_builtin_type_name in src/check.c) */
static int is_builtin_type_name_of(const char *name) {
	static const char *builtin[] = {"Maybe", "Str", "String", "Array", "Slice", "Map", "Nothing", "Never"};
	for (size_t i = 0; i < sizeof builtin / sizeof builtin[0]; i++) if (!strcmp(builtin[i], name)) return 1;
	return 0;
}
/* `#link("x") pub extern fn name`: that bracket before the words */
static int extern_linked(u32 key) {
	if (key < 4 || toks.v[key - 1].kind != T_FN || toks.v[key - 2].kind != T_EXTERN) return 0;
	return toks.v[key - 3].kind == T_RPAREN || (toks.v[key - 3].kind == T_PUB && toks.v[key - 4].kind == T_RPAREN);
}
static int all_caps(const char *name, i64 n) {
	for (i64 i = 0; i < n; i++) if (name[i] >= 'a' && name[i] <= 'z') return 0;
	return 1;
}
/* is one of these names the N of [N]T or [mod::N]T? */
static int sizes_an_array(VecU32 *refs) {
	for (u32 i = 0; i < refs->n; i++) {
		u32 t = refs->v[i];
		if (t < 2) continue;   /* a [ and what stands before it come first */
		u32 lb = t >= 4 && toks.v[t - 1].kind == T_COLONCOLON ? t - 3 : t - 1;
		if (lb < 1 || toks.v[lb].kind != T_LBRACK || toks.v[t + 1].kind != T_RBRACK) continue;
		/* not the n of a[n]: what follows the ] is a type */
		int before = toks.v[lb - 1].kind, after = toks.v[t + 2].kind;
		if (before == T_IDENT || before == T_TIDENT || before == T_RPAREN) continue;
		if (after == T_TIDENT || after == T_LBRACK || after == T_STAR || after == T_QUESTION || (after >= T_INT_T && after <= T_BOOL_T)) return 1;
	}
	return 0;
}
static int is_field_token(u32 t) {
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) if (NK(tok_nodes[k]) == N_FIELD) return 1;
	return 0;
}
/* did the checker write JSON conversions from the field at t? They sit at its place, under its name */
static int json_uses_field(u32 t) {
	for (u32 p = 0; p < toks.n; p++) if (toks.v[p].pad && toks.v[p].mod == toks.v[t].mod && toks.v[p].off == toks.v[t].off && TOKSTR(p) == TOKSTR(t)) return 1;
	return 0;
}
/* does the lexer read this as a type's name: a capital start, and a lowercase letter or under two capitals? */
static int reads_as_type(const char *name, i64 n) {
	int lower = 0, caps = 0;
	for (i64 i = 0; i < n; i++) { if (name[i] >= 'a' && name[i] <= 'z') lower = 1; else if (name[i] >= 'A' && name[i] <= 'Z') caps++; }
	return n > 0 && name[0] >= 'A' && name[0] <= 'Z' && (lower || caps < 2);
}
/* Why the variant v cannot be renamed to name, or NULL. Another variant's name would merge the two, and an arm of x as T.{
 * that means v for one enum and another variant for another can't follow one of them. */
static const char *variant_rename_problem(u32 v, const char *name, i64 n) {
	if (!reads_as_type(name, n)) return " cannot name a variant, it reads as a value: write it like Green";
	u32 en = enum_of_variant(v);
	if (en != NONE && strcmp(name, str_of(TOKSTR(v))))
		for (u32 i = 0; i < NB(en); i++) if (!strcmp(name, str_of(TOKSTR(NT(extra.v[NA(en) + i]))))) return " is already a variant of this enum";
	for (u32 t = 0; t < toks.n; t++) {
		if (u32map_get(&arm_head, t) == NONE || TOKSTR(t) != TOKSTR(v)) continue;
		int mixed = 0, here = 0;
		arm_checked(t, &mixed);
		for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) here |= NK(tok_nodes[k]) == N_ARM && arm_instance_variant(tok_nodes[k]) == v;
		if (mixed && here)
			return " can't be its new name: x as T.{ in a generic matches this variant and another enum's of its name, and one arm can't follow both";
	}
	return NULL;
}
static int local_visible(u32 t, u32 at);
static u32 local_block(u32 t);
static int is_keyword(const char *name) {
	for (int k = T_KW_FIRST; k < T_COUNT; k++) if (!strcmp(tok_name(k), name)) return 1;
	return 0;
}
/* is the name token t a local's binding? In a generic nothing instantiates it has no declaration */
static int binds_local(u32 t) {
	if (tok_local[t] == t) return 1;
	u32 d = tok_decl[t];
	return d != NONE && decls.v[d].name == TOKSTR(t) && (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_PARAM || decls.v[d].kind == D_BLOCKPARAM);
}
/* can t stand for what a name means in its scope? Not v.x, mod::x or mod::, an argument's or field's own name, a label, a variant or T */
static int bare_name(u32 t) {
	int k = toks.v[t].kind;
	if ((k != T_IDENT && k != T_TIDENT) || toks.v[t].pad || t == 0 || t + 1 >= toks.n) return 0;
	int before = toks.v[t - 1].kind;
	if (before == T_DOT || before == T_COLONCOLON || toks.v[t + 1].kind == T_COLONCOLON) return 0;
	if (u32map_get(&tok_label, t) != NONE || u32map_get(&tok_tparam, t) != NONE || u32map_get(&arm_head, t) != NONE || declares_variant(t) || named_looks(t) || parser_word(t)) return 0;
	return binds_local(t) || !declares_itself(t);
}
/* the local key, to be called new. Another binding of that name must not catch key's uses, nor key catch uses of whatever it means now. */
static const char *local_problem(u32 key, StrId fresh, VecU32 *refs) {
	Module *m = &mods.v[toks.v[key].mod];
	u32 block = local_block(key);
	VecU32 inner = {0}, uses = {0};
	const char *why = NULL;
	for (u32 t = m->tok_first; t < m->tok_end && !why; t++) {
		if (TOKSTR(t) != fresh || !bare_name(t)) continue;
		if (!binds_local(t)) vpush(uses, t);
		else if (local_block(t) == block) why = " is already declared in this scope";
		else if (t > key) vpush(inner, t);
	}
	for (u32 i = 0; i < inner.n && !why; i++)
		for (u32 r = 0; r < refs->n && !why; r++)
			if (local_visible(inner.v[i], refs->v[r])) why = " would be caught by another local of that name around a use";
	for (u32 u = 0; u < uses.n && !why; u++) {
		if (!local_visible(key, uses.v[u])) continue;
		int inside = 0;
		for (u32 i = 0; i < inner.n && !inside; i++) inside = local_visible(inner.v[i], uses.v[u]);
		if (!inside) why = " already means something else where this local is visible";
	}
	free(inner.v); free(uses.v);
	return why;
}
/* the function, type or global d, to be called fresh: nothing where it is declared or used bare may have or catch that name */
static const char *top_problem(u32 d, StrId fresh, VecU32 *refs) {
	u32 unit = decls.v[d].mod < mods.n ? mods.v[decls.v[d].mod].unit : NONE;
	if (unit == NONE) return NULL;
	if (module_lookup(unit, fresh) != NONE) return " is already declared in this module";
	int is_fn = decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN;
	/* x.fill() would match both, and that is an error */
	if (is_fn && name_in(unit, fresh, 1) != NONE) return " is a function of the prelude";
	VecU32 units = {0}, locals = {0};
	const char *why = NULL;
	vpush(units, unit);
	for (u32 i = 0; i < refs->n; i++) {
		u32 r = refs->v[i], u = mods.v[toks.v[r].mod].unit, seen = 0;
		if (u == unit || !bare_name(r)) continue;
		for (u32 k = 0; k < units.n; k++) seen |= units.v[k] == u;
		if (seen) continue;
		vpush(units, u);
		if (module_lookup(u, fresh) != NONE) why = " is already declared in a module that uses this one";
	}
	for (u32 t = 0; t < toks.n && !why; t++) if (TOKSTR(t) == fresh && !toks.v[t].pad && bare_name(t) && binds_local(t)) vpush(locals, t);
	for (u32 t = 0; t < toks.n && !why; t++) {
		if (TOKSTR(t) != fresh || toks.v[t].pad) continue;
		int here = 0;
		for (u32 k = 0; k < units.n; k++) here |= units.v[k] == mods.v[toks.v[t].mod].unit;
		if (!here) continue;
		/* a function of the module goes before the prelude's for x.len() */
		if (is_fn && t > 0 && t + 1 < toks.n && toks.v[t - 1].kind == T_DOT && toks.v[t + 1].kind == T_LPAREN) {
			why = " is already called as a method in this module, and this function could take those calls";
			break;
		}
		/* mem:: means the prelude's until a declaration takes the name */
		if (t + 1 < toks.n && toks.v[t].kind == T_IDENT && toks.v[t + 1].kind == T_COLONCOLON && (t == 0 || toks.v[t - 1].kind != T_COLONCOLON)) {
			why = " is already a module's name in this module";
			break;
		}
		if (!bare_name(t) || binds_local(t)) continue;
		int local = 0;
		for (u32 i = 0; i < locals.n && !local; i++) local = local_visible(locals.v[i], t);
		if (!local) why = " already means something else in this module";
	}
	for (u32 i = 0; i < locals.n && !why; i++)
		for (u32 r = 0; r < refs->n && !why; r++)
			if (bare_name(refs->v[r]) && local_visible(locals.v[i], refs->v[r])) why = " would be caught by a local of that name around a use";
	/* struct Foo called T, inside a fn f[T] that uses Foo */
	for (u32 t = 0; t < toks.n && !why; t++) {
		if (u32map_get(&tok_tparam, t) != t || TOKSTR(t) != fresh) continue;
		u32 lb = tparam_owner(t) + 1, end = generic_end(lb);
		for (u32 r = 0; r < refs->n && !why; r++) if (refs->v[r] >= lb && refs->v[r] < end) why = " is a type parameter of a generic that uses this type";
	}
	free(units.v); free(locals.v);
	return why;
}
/* the field at key, to be called new: is that a field beside it? */
static int field_beside(u32 key, StrId fresh) {
	for (u32 n = 0; n < nodes.n; n++) {
		u32 first = NONE, count = 0;
		if (NK(n) == N_STRUCT || NK(n) == N_ERROR) { first = NA(n); count = NB(n); }
		else if (NK(n) == N_VARIANT && (NF(n) & F_HASFIELDS)) { first = NB(n); count = NX(n); }
		if (first == NONE || field_in_list(first, count, TOKSTR(key)) != key) continue;
		return field_in_list(first, count, fresh) != NONE;
	}
	return 0;
}
/* the parameter at key, to be called new: is that a parameter beside it, in its brackets? */
static int param_beside(u32 key, StrId fresh) {
	Module *m = &mods.v[toks.v[key].mod];
	u32 open = key;
	for (int depth = 0; ; open--) {
		if (open <= m->tok_first) return 0;
		int kind = toks.v[open - 1].kind;
		if (kind == T_LBRACE || kind == T_RBRACE) return 0;   /* a let, or a block's x => */
		if (kind == T_RPAREN) depth++;
		else if (kind == T_LPAREN && depth-- == 0) break;
	}
	u32 close = match_close(open - 1, m->tok_end);
	int depth = 0;
	for (u32 t = open; t < close; t++) {
		int kind = toks.v[t].kind;
		if (kind == T_LPAREN || kind == T_LBRACK) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
		else if (depth == 0 && TOKSTR(t) == fresh && toks.v[t + 1].kind == T_COLON) return 1;
	}
	return 0;
}
/* the name of the function whose brackets hold the parameter at key: f of fn f[T](key: int); NONE if it has none */
static StrId param_fn_name(u32 key) {
	u32 k = key;
	for (int depth = 0; ; k--) {
		if (k <= mods.v[toks.v[key].mod].tok_first) return NONE;
		int kind = toks.v[k - 1].kind;
		if (kind == T_RPAREN) depth++;
		else if (kind == T_LPAREN && depth-- == 0) break;
	}
	if (k < 2) return NONE;
	k -= 2;   /* before the ( */
	if (toks.v[k].kind == T_RBRACK) while (k > 0 && toks.v[k].kind != T_LBRACK) k--;
	if (toks.v[k].kind == T_LBRACK) { if (!k) return NONE; k--; }
	return toks.v[k].kind == T_IDENT ? TOKSTR(k) : NONE;
}
/* could the x = 1 at t mean the field or parameter at key, where nothing says what is called? v.f(x = 1) if key is a
 * parameter of an f; T(x = 1) if key is a field. A bare f(x = 1) goes by f */
static int named_may_mean(u32 t, u32 key, int field) {
	StrId fn = field ? NONE : param_fn_name(key);
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k], call = NK(n) == N_NAMED ? u32map_get(&named_call, n) : NONE;
		if (call == NONE || named_target(n).tok != NONE) continue;
		if (!field && NK(call) == N_DOTCALL && TOKSTR(NT(call)) == fn) return 1;
		if (field && NK(call) == N_CALL && NA(call) < nodes.n && NK(NA(call)) == N_TYPEREF) return 1;
	}
	return 0;
}
/* Does a generic share a name token between this and something else, or leave one no check can place?
 * One instance of v.x may read Foo.x and another Bar.x; a generic nothing instantiates has a v.x of no known type. */
static const char *generic_problem(u32 key, int is_decl_key, int is_fn, VecU32 *refs) {
	for (u32 i = 0; i < refs->n; i++) {
		u32 t = refs->v[i];
		for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
			u32 n = tok_nodes[k], fi = node_field(n);
			if (fi != NONE && tfields.v[fi].tok != key) return " can't be its new name alone: a generic reads this name from another type too";
			if (NK(n) == N_NAMED) {
				u32 to = named_target(n).tok;
				if (to != NONE && to != key) return " can't be its new name alone: a generic names this for another type too";
			}
			if (is_decl_key) {
				u32 r = node_decl(n);
				if (r != NONE && decls.v[own_root(r)].tok != key && u32map_get(&tok_tparam, t) == NONE)
					return " can't be its new name alone: a generic means another function by this name too";
			}
		}
	}
	StrId old = TOKSTR(key);
	for (u32 t = 0; t < toks.n; t++) {
		if (TOKSTR(t) != old || toks.v[t].pad || mods.v[toks.v[t].mod].is_std ||
				(toks.v[t].kind != T_IDENT && toks.v[t].kind != T_TIDENT) || !unanswered(t))
			continue;
		int mine = 0;
		for (u32 i = 0; i < refs->n && !mine; i++) mine = refs->v[i] == t;
		if (mine) continue;
		int field = is_field_token(key);
		if (t > 0 && toks.v[t - 1].kind == T_DOT) {
			if ((field || is_fn) && member_as_written(t, 0) == NONE && member_as_written(t, 1) == NONE)
				return " can't be its new name yet: a generic nothing instantiates uses .name on a type no one can tell";
		}
		else if (!is_fn && named_looks(t) && named_may_mean(t, key, field))
			return " can't be its new name yet: a generic nothing instantiates names this argument in a call no one can tell";
		else if (is_fn && bare_name(t) && tok_local[t] == NONE && tok_decl[t] == NONE && pc_decl_at(toks.v[t].mod, toks.v[t].off) < 0)
			return " can't be its new name yet: a generic nothing instantiates calls this name and nothing says which it means";
	}
	return NULL;
}
/* What is wrong with name as the new name of what is at off; "" if nothing. Labels have their own below.
 * Variants and type parameters: another T or a real type used inside the generic would be taken over, silently. */
PStr pc_rename_problem(i64 f, i64 off, const u8 *p, i64 n) {
	sb_reset();
	u32 t = checked ? tok_at(f, off) : NONE;
	if (t == NONE || u32map_get(&tok_label, t) != NONE) return sb_str();
	char *name = cstr(p, n);
	const char *why = NULL;
	u32 v = variant_tok(t);
	i64 d0 = pc_decl_at(f, off);
	if (!strcmp(name, str_of(TOKSTR(t)))) {
	} else if (v != NONE) why = variant_rename_problem(v, name, n);
	else if (u32map_get(&tok_tparam, t) != NONE) {
		u32 key = u32map_get(&tok_tparam, t), lb = tparam_owner(key) + 1, end = generic_end(lb);
		if (!reads_as_type(name, n)) why = " cannot name a type parameter, it reads as a value: write it like T or Item";
		else for (u32 k = lb; k < end && !why; k++)
			if (toks.v[k].kind == T_TIDENT && !strcmp(str_of(TOKSTR(k)), name)) why = " is already used in this declaration";
	} else if (is_keyword(name)) why = " is a word of the language";
	else {
		u32 d = d0 >= 0 ? own_root((u32)d0) : NONE;
		i64 key = d != NONE ? (i64)decls.v[d].tok : pc_name_key(f, off);
		if (key >= 0) {
			int kind = d != NONE ? decls.v[d].kind : -1, is_type_name = kind == D_TYPE, is_fn = kind == D_FN || kind == D_EXTERN;
			i64 nrefs = d != NONE ? pc_refs(d) : pc_name_refs(key);
			VecU32 refs = {0};
			for (i64 i = 0; i < nrefs; i++) vpush(refs, found.v[i]);
			StrId fresh = intern(name, (u32)n), old = TOKSTR((u32)key);
			if (is_type_name ? !reads_as_type(name, n) : reads_as_type(name, n))
				why = is_type_name ? " cannot name a type, it reads as a value: write it like Point"
					: " cannot name this, it reads as a type: write it like point";
			else if (!strcmp(name, "_") && key > 0 && toks.v[key - 1].kind == T_LET &&
					(key < 2 || toks.v[key - 2].kind != T_IF))
				why = " would turn this binding into a discard";
			else if (is_type_name && is_builtin_type_name_of(name)) why = " is a builtin type";
			else if (is_fn && decls.v[d].name == intern_c("main") && decls.v[d].mod == 0) why = ": the program starts at main, it keeps its name";
			else if (kind == D_EXTERN && !extern_linked((u32)key)) why = ": it is the C function's name, write #link to keep that";
			else if (kind == D_STATIC && !all_caps(name, n) && sizes_an_array(&refs)) why = " cannot size an array, [N] reads capitals: write it like LIMIT";
			for (u32 i = 0; i < refs.n && !why; i++) {
				if (mods.v[toks.v[refs.v[i]].mod].is_std) why = ": std uses it by this name";
				else if (toks.v[refs.v[i]].pad) why = ": the language uses it by this name";
			}
			if (!why && kind == D_LOCAL) why = local_problem((u32)key, fresh, &refs);
			else if (!why && (kind == D_PARAM || kind == D_BLOCKPARAM || (kind < 0 && tok_local[key] == (u32)key))) {
				why = param_beside((u32)key, fresh) ? " is already a parameter here" : local_problem((u32)key, fresh, &refs);
			} else if (!why && kind < 0 && !is_field_token((u32)key)) {
				if (param_beside((u32)key, fresh)) why = " is already a parameter here";
			} else if (!why && kind < 0) {
				if (field_beside((u32)key, fresh)) why = " is already a field of this type";
				else if (json_uses_field((u32)key)) why = ": a type's JSON is written and read with its field names";
			} else if (!why) why = top_problem(d, fresh, &refs);
			if (!why && kind != D_LOCAL && kind != D_BLOCKPARAM && kind != D_TYPE && kind != D_STATIC) why = generic_problem((u32)key, d != NONE, is_fn, &refs);
			if (!why && tok_local[key] == (u32)key) {
				/* a name the walk over a generic's body missed would be left behind */
				Module *m = &mods.v[toks.v[key].mod];
				for (u32 u = m->tok_first; u < m->tok_end && !why; u++)
					if (TOKSTR(u) == old && tok_local[u] == NONE && bare_name(u) && unanswered(u) && local_visible((u32)key, u))
						why = " can't be its new name yet: a generic nothing instantiates has a use no one can place";
			}
			free(refs.v);
		}
	}
	if (why) { sb_add(name, (size_t)n); sb_add(why, strlen(why)); }
	free(name);
	return sb_str();
}
/* do the labels at a and b have one loop around the other? */
static int labels_nest(u32 a, u32 b) {
	u32 end = mods.v[toks.v[a].mod].tok_end, outer = a < b ? a : b, inner = a < b ? b : a, body = loop_body(outer + 2, end);
	return body != NONE && inner > body && inner < match_close(body, end);
}
/* What is wrong with name as the new name of the label at off; "" if nothing, or it is no label.
 * A loop around it or inside it with that label would take over its breaks, or give it theirs. */
PStr pc_label_rename_problem(i64 f, i64 off, const u8 *p, i64 n) {
	sb_reset();
	u32 t = checked ? tok_at(f, off) : NONE;
	if (t == NONE || u32map_get(&tok_label, t) == NONE) return sb_str();
	char *name = cstr(p, n);
	u32 key = u32map_get(&tok_label, t);
	Module *m = &mods.v[toks.v[key].mod];
	const char *why = NULL;
	int lower = 0, caps = 0;
	for (i64 i = 0; i < n; i++) { if (name[i] >= 'a' && name[i] <= 'z') lower = 1; else if (name[i] >= 'A' && name[i] <= 'Z') caps++; }
	if (n == 0 || (name[0] >= 'A' && name[0] <= 'Z' && (lower || caps < 2))) why = " cannot name a label, it reads as a type: write it like outer";
	if (!why && is_keyword(name)) why = " is a word of the language";
	for (u32 k = m->tok_first; k < m->tok_end && !why; k++)
		if (u32map_get(&tok_label, k) == k && k != key && !strcmp(str_of(TOKSTR(k)), name) && labels_nest(k, key)) why = " is already a label around or inside this loop";
	if (why) { sb_add(name, (size_t)n); sb_add(why, strlen(why)); }
	free(name);
	return sb_str();
}

/* a token from pc_found, as a span */
PSpan pc_tok_span(i64 t) { return t >= 0 && t < toks.n ? tok_span((u32)t) : span_none(); }

/* ---- scope: the locals visible at a place ---- */

/* the matching close of the bracket at token k, or the file's last token */
static u32 match_close(u32 k, u32 end) {
	int depth = 0;
	for (u32 i = k; i < end; i++) {
		int kind = toks.v[i].kind;
		if (kind == T_LBRACE || kind == T_LPAREN || kind == T_LBRACK) depth++;
		else if (kind == T_RBRACE || kind == T_RPAREN || kind == T_RBRACK) { if (--depth == 0) return i; }
	}
	return end - 1;
}
/* the innermost { } around token t: its { , or NONE at the top level */
static u32 enclosing_brace(u32 t, u32 first) {
	int depth = 0;
	for (u32 i = t; i-- > first;) {
		int kind = toks.v[i].kind;
		if (kind == T_RBRACE) depth++;
		else if (kind == T_LBRACE) { if (depth == 0) return i; depth--; }
	}
	return NONE;
}
/* The tokens where a local is visible, from the tokens around its name: after `let` to the end of its
   block; a block's parameters (`{ x => `) in that block; a parameter in its function's body; a name
   bound by for, if let, orelse or a match in the first block after it. */
static int local_span(u32 t, u32 *open, u32 *visible_from, u32 *last) {
	Module *m = &mods.v[toks.v[t].mod];
	u32 first = m->tok_first, end = m->tok_end;
	*visible_from = t + 1;
	u32 n = u32map_get(&tok_binder, t), body = NONE;
	if (n < nodes.n) {
		if (NK(n) == N_FOR) body = parsed_loop_body(n);
		else if (NK(n) == N_ORELSE) body = extra.v[NB(n) + 2];
		else if (NK(n) == N_BLOCKEXPR) body = extra.v[NA(n) + 1 + extra.v[NA(n)]];
		else if (NK(n) == N_IFLET) {
			u32 rec = NA(n);
			body = (t == NT(n)) ? extra.v[rec + 1] : extra.v[rec + 2];
		}
	}
	if (body < nodes.n && NK(body) == N_BLOCK && toks.v[NT(body)].kind == T_LBRACE) {
		*open = NT(body);
		if (*open > t) *visible_from = *open;
		*last = match_close(*open, end);
		return 1;
	}
	u32 p = t;
	while (p > first && (toks.v[p - 1].kind == T_MUT || toks.v[p - 1].kind == T_OWN)) p--;
	int after_let = p > first && toks.v[p - 1].kind == T_LET;
	/* if let x = f() binds x for the if, not for the block around it as a let statement does */
	int if_let = after_let && p - 1 > first && toks.v[p - 2].kind == T_IF;
	u32 q = t + 1;
	while (q < end && (toks.v[q].kind == T_COMMA || toks.v[q].kind == T_IDENT || toks.v[q].kind == T_MUT || toks.v[q].kind == T_OWN)) q++;
	int block_param = q < end && toks.v[q].kind == T_FATARROW;
	*open = NONE;
	if ((after_let && !if_let) || block_param) *open = enclosing_brace(t, first);
	else {
		/* the first { after the name, outside brackets: a for's or an if let's body, a function's body */
		int depth = 0;
		for (u32 i = t + 1; i < end; i++) {
			int kind = toks.v[i].kind;
			if (kind == T_LPAREN || kind == T_LBRACK) depth++;
			else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
			else if (kind == T_LBRACE && depth <= 0) {   /* a parameter starts inside the ( */
				/* for x in { ... } { ... }: the first block is the value looped over */
				if (toks.v[i - 1].kind == T_IN) { i = match_close(i, end); continue; }
				*open = i; break;
			}
			else if (kind == T_THEN && depth <= 0) {
				/* if let x = f() then statement: x lasts to the else of this if, or to the end of the statement */
				u32 e = i + 1;
				for (int inner = 0; e < end; e++) {
					int ek = toks.v[e].kind;
					if (ek == T_LPAREN || ek == T_LBRACK || ek == T_LBRACE) inner++;
					else if (ek == T_RPAREN || ek == T_RBRACK || ek == T_RBRACE) { if (--inner < 0) break; }
					else if (inner == 0 && (ek == T_ELSE || ek == T_NL || ek == T_SEMI || ek == T_EOF)) break;
				}
				*open = i; *last = e - 1;
				return 1;
			}
		}
	}
	if (*open == NONE) return 0;
	*last = match_close(*open, end);
	return 1;
}
static int local_visible(u32 t, u32 at) {
	u32 open, from, last;
	return local_span(t, &open, &from, &last) && at >= from && at <= last;
}
/* what stands for the scope of the local at t: its { , or the then of a then-form if let; NONE for none */
static u32 local_block(u32 t) {
	u32 open, from, last;
	return local_span(t, &open, &from, &last) ? open : NONE;
}

/* the locals and parameters visible at off, innermost first, one per name */
i64 pc_scope(i64 f, i64 off) {
	found.n = 0;
	if (!checked || f < 0 || f >= mods.n) return 0;
	/* the token just before off */
	u32 lo = mods.v[f].tok_first, hi = mods.v[f].tok_end;
	if (lo >= hi) return 0;
	u32 at = lo;
	while (hi - lo > 1) { u32 mid = (lo + hi) / 2; if (toks.v[mid].off < off) lo = mid; else hi = mid; }
	at = lo;
	for (u32 d = decls.n; d-- > 0;) {
		Decl *dd = &decls.v[d];
		if (dd->kind != D_LOCAL && dd->kind != D_PARAM && dd->kind != D_BLOCKPARAM) continue;
		if (dd->tok >= toks.n || toks.v[dd->tok].mod != f || dd->name == NONE) continue;
		int dup = 0;
		for (u32 i = 0; i < found.n && !dup; i++) dup = decls.v[found.v[i]].name == dd->name;
		if (dup || !local_visible(dd->tok, at)) continue;
		vpush(found, d);
	}
	/* innermost first: the latest name token first */
	for (u32 i = 1; i < found.n; i++) for (u32 j = i; j > 0 && decls.v[found.v[j]].tok > decls.v[found.v[j - 1]].tok; j--) {
		u32 x = found.v[j]; found.v[j] = found.v[j - 1]; found.v[j - 1] = x;
	}
	return found.n;
}

/* ---- members: what can follow a dot ---- */

/* fn Type.name(..): called by its name only, never as x.Type.name() */
static int on_type(u32 d) { return strchr(str_of(decls.v[d].name), '.') != NULL; }
/* a function whose first parameter takes t (or a pointer to it): t.f() calls it */
static int takes_first(u32 d, TypeId t) {
	Decl *dd = &decls.v[d];
	if (dd->kind != D_FN || (dd->flags & DF_INSTANCE) || on_type(d)) return 0;
	u32 rec = NA(dd->node);
	if (dd->node >= nodes.n || extra.v[rec + 1] == 0) return 0;
	Sig *s = decl_sig(d);
	if (s && !(dd->flags & DF_GENERIC) && s->np) {
		TypeId p = sparams.v[s->pstart].type;
		while (p < types.n && TK(p) == TY_PTR) p = types.v[p].a;
		if (p == t) return 1;
		if (p == TYPE_STR && TK(t) == TY_STRING) return 1;   /* a String passes as a Str: t.trim() */
		if (p < types.n && types.v[p].decl != NONE && types.v[p].decl == types.v[t].decl && TK(t) != TY_PTR) return 1;
		return 0;
	}
	/* a generic or builtin function: the name its first parameter's type is spelt with */
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (pn < nodes.n && NK(pn) == N_TY_PTR) pn = NA(pn);
	if (pn >= nodes.n || NK(pn) != N_TY_NAME) return 0;
	const char *want = str_of(extra.v[NB(pn) + 1]);
	const char *have = NULL;
	switch (TK(t)) {
	case TY_ARRAY: return !strcmp(want, "Array") || !strcmp(want, "Slice");
	case TY_FIXED: have = "Slice"; break;
	case TY_SLICE: have = "Slice"; break;
	case TY_MAP: have = "Map"; break;
	case TY_STR: have = "Str"; break;
	case TY_STRING: return !strcmp(want, "String") || !strcmp(want, "Str");
	case TY_THREAD: have = "Thread"; break;
	case TY_CHANNEL: have = "Channel"; break;
	case TY_OPT: have = "Maybe"; break;
	default:
		if (types.v[t].decl != NONE) have = str_of(decls.v[types.v[t].decl].name);
		else if (types.v[t].name != NONE) have = str_of(types.v[t].name);
	}
	return have && !strcmp(want, have);
}
/* the functions t.f() can call from file f: those of t's module, of f's module and of the prelude whose
   first parameter takes t, pub unless in f's own module */
i64 pc_members(i64 t, i64 f) {
	found.n = 0;
	TypeId b = deref(t);
	if (!checked || b == NONE) return 0;
	u32 own = f >= 0 && f < mods.n ? mods.v[f].unit : NONE;
	u32 tm = types.v[b].decl != NONE ? decls.v[types.v[b].decl].mod : NONE;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		int mine = dd->mod == own;
		int where = mine || dd->mod == tm || is_prelude_mod(dd->mod);
		if (!where || (!mine && !(dd->flags & DF_PUB))) continue;
		if (takes_first(d, b)) vpush(found, d);
	}
	return found.n;
}

/* The functions that take a value of t's type at some parameter and are not t.f() members, as triples in found:
   the function, the parameter's index, how the parameter takes it (TAKES_ of pomarc.h). From f's module
   and the modules f imports, which f can name; for a type the program declares, not an arena or an allocator, which nearly all take. */
/* How generic_taker found the parameter takes the value */
static u32 generic_takes;
static u32 written_params(u32 d, u32 *count);
/* The first parameter of the generic function d whose type, as its header writes it, names the type b declared in
   module tm: net::Listener, *mut Listener; -1 for none. A generic's types are not resolved, so this goes by names. */
static int generic_taker(u32 d, TypeId b, u32 tm) {
	u32 count = 0, first = written_params(d, &count);
	for (u32 k = 0; first != NONE && k < count; k++) {
		u32 ty = NA(extra.v[first + k]), ptr = NONE;
		if (ty < nodes.n && NK(ty) == N_TY_PTR) ptr = ty;
		ty = through_pointers(ty);
		if (ty >= nodes.n || NK(ty) != N_TY_NAME || extra.v[NB(ty)] != 1) continue;
		if (extra.v[NB(ty) + 1] != decls.v[types.v[b].decl].name) continue;
		u32 m = NA(ty) == NONE ? decls.v[d].mod : qual_module(decls.v[d].mod, NA(ty));
		if (m != tm) continue;
		generic_takes = ptr != NONE ? (NF(ptr) & F_MUT ? TAKES_WRITABLE : TAKES_POINTER) : (NF(ty) & F_OWN) || type_is_own(b) ? TAKES_OWN : TAKES_VALUE;
		return (int)k;
	}
	return -1;
}
static int memory_type(TypeId t);
i64 pc_takers(i64 t, i64 f) {
	found.n = 0;
	TypeId b = deref(t);
	if (!checked || b == NONE || types.v[b].decl == NONE || memory_type(b)) return 0;
	if (TK(b) != TY_STRUCT && TK(b) != TY_ENUM) return 0;
	u32 own = f >= 0 && f < mods.n ? mods.v[f].unit : NONE;
	u32 tm = decls.v[types.v[b].decl].mod;
	u8 *imports = xcalloc(mods.n + 1);   /* the modules f's module names with an import */
	for (u32 i = 0; i < decls.n; i++)
		if (decls.v[i].kind == D_IMPORT && decls.v[i].mod == own && decls.v[i].aux < mods.n) imports[decls.v[i].aux] = 1;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind != D_FN || (dd->flags & DF_INSTANCE) || dd->hook != NONE) continue;   /* a hook is called through its hook */
		int mine = dd->mod == own, imported = dd->mod < mods.n && imports[dd->mod];
		if (!mine && !(dd->flags & DF_PUB)) continue;
		if (!mine && !imported) continue;   /* no way to name it from f */
		Sig *s = decl_sig(d);
		if (!s || (dd->flags & DF_GENERIC)) {
			int k = generic_taker(d, b, tm);
			if (k > 0 || (k == 0 && ((imported && dd->mod != tm) || on_type(d)))) { vpush(found, d); vpush(found, (u32)k); vpush(found, generic_takes); }
			continue;
		}
		for (u32 k = 0; k < s->np; k++) {
			SigParam *sp = &sparams.v[s->pstart + k];
			TypeId p = sp->type;
			if (!is_type(p)) continue;
			TypeId pb = deref(p);
			if (pb != b) continue;
			if (k == 0 && (mine || dd->mod == tm) && !on_type(d)) break;   /* a member: pc_members has it */
			vpush(found, d);
			vpush(found, k);
			vpush(found, TK(p) == TY_PTR ? (types.v[p].b ? TAKES_WRITABLE : TAKES_POINTER) : sp->own || type_is_own(p) ? TAKES_OWN : TAKES_VALUE);
			break;
		}
	}
	free(imports);
	return found.n / 3;
}

PStr pc_type_str(i64 t) {
	if (!is_type(t)) return pstr_none();
	const char *ts = type_str((TypeId)t);
	sb_reset(); sb_add(ts, strlen(ts));
	return sb_str();
}

/* ---- the tokens of a file, for an editor's highlighting ---- */

/* what each token is: the SEM_* and SM_* of pomarc.h */
static VEC(PToken) ftoks;

/* an arena, a heap, an Allocator, or a pointer to one: the memory a call is given */
static int memory_type(TypeId t) {
	if (t >= types.n || t == TYPE_BAD) return 0;
	Type *ty = &types.v[t];
	if (ty->kind == TY_PTR || ty->kind == TY_OPT) return memory_type(ty->a);
	if (ty->kind == TY_FNPTR && (ty->flags & TF_ALLOC)) return 1;
	if (ty->kind == TY_STRUCT && ty->name != NONE) {
		const char *n = str_of(ty->name);
		if (!strcmp(n, "Allocator") || !strcmp(n, "Arena") || !strcmp(n, "Heap") || !strcmp(n, "Temp")) return 1;
	}
	return 0;
}

static int decl_sem(u32 d, u32 t, i64 *mm) {
	Decl *dd = &decls.v[d];
	if (dd->mod < mods.n && mods.v[dd->mod].is_std) *mm |= SM_STD;
	if ((dd->kind == D_FN || dd->kind == D_EXTERN) && dd->aux < sigs.n && sigs.v[dd->aux].is_alloc) *mm |= SM_MEMORY;
	else if (memory_type(dd->type)) *mm |= SM_MEMORY;
	switch (dd->kind) {
	case D_FN: case D_EXTERN: return t > 0 && toks.v[t - 1].kind == T_DOT ? SEM_METHOD : SEM_FUNCTION;
	case D_TYPE: return SEM_TYPE;
	case D_IMPORT: return SEM_NAMESPACE;
	case D_STATIC: *mm |= SM_STATIC | ((dd->flags & DF_MUT) ? SM_MUT : SM_READONLY); return SEM_VAR;
	case D_PARAM: case D_BLOCKPARAM: return SEM_PARAM;
	case D_LOCAL: *mm |= (dd->flags & DF_MUT) ? SM_MUT : SM_READONLY; return SEM_VAR;
	}
	return SEM_NONE;
}

static int ident_sem(u32 t, i64 *mm, const u8 *is_field) {
	if (discard_token(t)) return SEM_KEYWORD;
	if (u32map_get(&tok_tparam, t) != NONE) { if (u32map_get(&tok_tparam, t) == t) *mm |= SM_DECL; return SEM_TPARAM; }
	/* before tok_decl: the local of an if own x as is declared at its arm */
	if (u32map_get(&arm_head, t) != NONE) return arm_error(t) != NONE ? SEM_TYPE : SEM_VARIANT;
	if (is_field[t]) { *mm |= SM_DECL; return SEM_FIELD; }
	if (tok_decl && tok_decl[t] != NONE) { *mm |= SM_DECL; return decl_sem(tok_decl[t], t, mm); }
	int after_dot = t > 0 && toks.v[t - 1].kind == T_DOT;
	if (t + 1 < toks.n && toks.v[t + 1].kind == T_COLONCOLON) return SEM_NAMESPACE;
	u32 best = NONE; int bs = -1;
	if (tok_first_node) for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		if (node_cfl[n] & C_BUILTIN) continue;   /* the costly lookup, for a name that is a call anyway */
		int s = node_score(n);
		if (s > bs) { bs = s; best = n; }
	}
	if (best != NONE) {
		if (node_field(best) != NONE) return SEM_FIELD;
		u32 r = node_ref[best];
		if (r < decls.n && !(node_cfl[best] & C_FNCALL)) return decl_sem(r, t, mm);
		if (call_of && call_of[best] != NONE) {
			if (toks.v[t].kind == T_TIDENT) return after_dot ? SEM_VARIANT : SEM_TYPE;   /* Point(...), Shape.Rect(...) */
			return after_dot ? SEM_METHOD : SEM_FUNCTION;
		}
		TypeId ty = node_type[best];
		if (NK(best) == N_TY_NAME && ty < types.n && ty != TYPE_BAD) {
			return (types.v[ty].flags & TF_VARIANT) ? SEM_VARIANT : SEM_TYPE;
		}
	}
	/* what checking never reached (a generic body no one instantiates), by its looks */
	if (toks.v[t].kind == T_TIDENT) {
		if (after_dot) return SEM_VARIANT;
		if (tok_first_node) for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
			if (NK(tok_nodes[k]) == N_VARIANT) { *mm |= SM_DECL; return SEM_VARIANT; }
		}
		return SEM_TYPE;
	}
	if (t + 1 < toks.n && (toks.v[t + 1].kind == T_LPAREN || toks.v[t + 1].kind == T_LBRACK)) return after_dot ? SEM_METHOD : SEM_FUNCTION;
	if (after_dot) return SEM_FIELD;
	return SEM_VAR;
}

static void comments_in(const char *s, u32 a, u32 b) {
	for (u32 i = a; i + 1 < b; i++) {
		if (s[i] != '/' || s[i + 1] != '/') continue;
		u32 e = i;
		while (e < b && s[e] != '\n') e++;
		PToken c = {i, e - i, SEM_COMMENT, 0};
		vpush(ftoks, c);
		i = e;
	}
}

/* The tokens of file f with what they are, comments among them, in order; their count. */
i64 pc_tokens(i64 f) {
	ftoks.n = 0;
	if (f < 0 || f >= mods.n) return 0;
	Module *m = &mods.v[f];
	u32 lo = m->tok_first, hi = m->tok_end;
	u8 *volatile is_field = NULL;
	jmp_buf ojb, *old_oom = xoom_bail;
	if (setjmp(ojb)) { xoom_bail = old_oom; free(is_field); ftoks.n = 0; return 0; }
	xoom_bail = &ojb;
	is_field = xcalloc((size_t)toks.n + 1);   /* the names of fields where their types declare them */
	for (u32 i = 0; i < tfields.n; i++) if (tfields.v[i].tok >= lo && tfields.v[i].tok < hi) is_field[tfields.v[i].tok] = 1;
	u32 at = 0;
	for (u32 t = lo; t < hi; t++) {
		Tok k = toks.v[t];
		if (k.kind == T_EOF) break;
		u32 len = tok_len(t);
		comments_in(m->src, at, k.off);
		if (k.off + len > at) at = k.off + len;
		i64 mods_ = 0;
		int sem = SEM_NONE;
		if (k.kind == T_IDENT || k.kind == T_TIDENT) sem = ident_sem(t, &mods_, is_field);
		else if (k.kind == T_STR || k.kind == T_CHAR || k.kind == T_STR_HEAD || k.kind == T_STR_MID || k.kind == T_STR_TAIL) sem = SEM_STRING;
		else if (k.kind == T_INT || k.kind == T_FLOAT) sem = SEM_NUMBER;
		else if (k.kind == T_DIRECTIVE) {
			sem = SEM_DIRECTIVE;
			if (!strcmp(str_of(TOKSTR(t)), "#alloc")) mods_ |= SM_MEMORY;
		}
		else if (k.kind >= T_INT_T && k.kind <= T_BOOL_T) { sem = SEM_TYPE; mods_ |= SM_STD; }
		else if (k.kind == T_ERROR || (k.kind >= T_KW_FIRST && k.kind < T_COUNT)) {
			sem = (k.kind == T_AND || k.kind == T_OR || k.kind == T_NOT) ? SEM_OPERATOR : SEM_KEYWORD;
			if (k.kind == T_MUT || k.kind == T_SET || k.kind == T_OWN) mods_ |= SM_MUT;   /* the keywords that write or give away */
		}
		else if (k.kind >= T_PLUS && k.kind <= T_TILDE && k.kind != T_EQ) sem = SEM_OPERATOR;
		if (k.kind == T_NL || len == 0) continue;
		PToken p = {k.off, len, sem, mods_};
		vpush(ftoks, p);
	}
	comments_in(m->src, at, m->src_len);
	xoom_bail = old_oom;
	free(is_field);
	return ftoks.n;
}
/* the keywords and directives of the language */
i64 pc_word_count(void) { return word_count(); }
PStr pc_word(i64 i) {
	PStr none = {"", 0};
	if (i < 0 || i >= word_count()) return none;
	const char *w = word_name((int)i);
	PStr r = {w, (i64)strlen(w)};
	return r;
}
PToken pc_token(i64 i) {
	PToken none = {0, 0, SEM_NONE, 0};
	return i >= 0 && i < ftoks.n ? ftoks.v[i] : none;
}

/* ---- a file on the side ---- */

/* The top-level declarations of src, which need not be loaded: kind (D_FN, D_EXTERN, D_TYPE, D_STATIC),
 * the name's offset and length, pub or not. Lexed and parsed on the side and taken back off, like pc_fmt,
 * so a loaded program stays as it was. For an editor's search through files no program imports. */
static VEC(POutline) outline;

i64 pc_outline(const u8 *src, i64 n) {
	outline.n = 0;
	u32 ntoks = toks.n, nvals = tok_val.n, nnums = nums.n, nmods = mods.n, nerr = n_errors, ndiag = diags.n, nn, ne, ng;
	parse_marks(&nn, &ne, &ng);
	int collect = diag_collect, pu = parsed_use;
	jmp_buf *bail = diag_bail, *old_oom = xoom_bail;
	jmp_buf ojb;
	if (setjmp(ojb)) {
		xoom_bail = old_oom; diag_bail = bail;
		outline.n = 0;
		for (u32 i = nmods; i < mods.n; i++) { free(mods.v[i].src); free(mods.v[i].path); free(mods.v[i].line_start); }
		mods.n = nmods; toks.n = ntoks; tok_val.n = nvals; nums.n = nnums;
		parse_truncate(nn, ne, ng); parsed_use = pu;
		diag_truncate(ndiag); n_errors = nerr; diag_collect = collect;
		return 0;
	}
	xoom_bail = &ojb;
	if (!ready) { types_init(); ready = 1; }
	diag_collect = 1;
	Module m = {0};
	m.src = cstr(src, n); m.src_len = (u32)n;
	m.path = xstrdup("<outline>");
	m.name = intern_c("outline");
	m.root = NONE;
	vpush(mods, m);
	u32 mi = mods.n - 1;
	mods.v[mi].unit = mi;
	jmp_buf jb; diag_bail = &jb;
	if (!setjmp(jb)) {
		lex_module(mi);
		u32 root = parse_module(mi);
		for (u32 i = 0; root != NONE && i < NB(root); i++) {
			u32 x = extra.v[NA(root) + i];
			int kind = -1;
			switch (NK(x)) {
			case N_FN: kind = D_FN; break;
			case N_EXTERN: kind = D_EXTERN; break;
			case N_STRUCT: case N_ENUM: case N_ERROR: case N_ERRSET: kind = D_TYPE; break;
			case N_STATIC: if (!(NF(x) & F_DISCARD)) kind = D_STATIC; break;
			}
			if (kind < 0 || NT(x) >= toks.n) continue;
			POutline o = {kind, toks.v[NT(x)].off, tok_len(NT(x)), (NF(x) & F_PUB) != 0};
			/* fn Point.zero: the outline names Point.zero */
			if (NK(x) == N_FN && NB(x)) { o.len = toks.v[NT(x)].off + o.len - toks.v[NB(x)].off; o.off = toks.v[NB(x)].off; }
			vpush(outline, o);
		}
	}
	xoom_bail = old_oom;
	diag_bail = bail;
	for (u32 i = nmods; i < mods.n; i++) { free(mods.v[i].src); free(mods.v[i].path); free(mods.v[i].line_start); }
	mods.n = nmods; toks.n = ntoks; tok_val.n = nvals; nums.n = nnums;
	parse_truncate(nn, ne, ng);
	parsed_use = pu;
	diag_truncate(ndiag);
	n_errors = nerr; diag_collect = collect;
	return outline.n;
}
POutline pc_outline_item(i64 i) {
	POutline none = {-1, 0, 0, 0};
	return i >= 0 && i < outline.n ? outline.v[i] : none;
}

/* ---- formatting ---- */

/* src formatted as pomar fmt would; the length is -1 when it does not parse or cannot be formatted */
PStr pc_fmt(const u8 *src, i64 n) {
	char *volatile res = NULL; u32 rn = 0;
	jmp_buf ojb, *old_oom = xoom_bail;
	if (setjmp(ojb)) { xoom_bail = old_oom; free(res); return pstr_none(); }
	xoom_bail = &ojb;
	int bad = fmt_text((const char *)src, (u32)n, (char **)&res, &rn);
	if (bad) { xoom_bail = old_oom; return pstr_none(); }
	sb_reset(); sb_add(res, rn); free(res); res = NULL;
	xoom_bail = old_oom;
	return sb_str();
}

/* ---- memory: where arenas and heaps are made, and which one each call is given ----
 *
 * pc_memory_sites lists every mem::Arena.create and heap::Heap.create outside std; pc_memory_passes, every
 * argument a function or global initializer passes for a parameter that is an arena, a heap, an Allocator or
 * a Temp, with what the argument was made from. A site is known by its call's node. Both read the checked
 * program: a generic's body is skipped, its instances are walked. Read the lists with pc_memory_site and
 * pc_memory_pass. */
static VEC(PMemSite) msites;
static VEC(PMemPass) mpasses;
static u32 mwalked;                      /* the function or global walked */
static int mloop, mblock;                /* loops and block arguments around the node walked */
static VecU32 mtemps;                    /* the StrIds of the locals a temp_begin opened and no temp_end closed yet */
static VecU32 mlets;                     /* in twos, the locals the walk passed and the value each is bound to */
static PSpan mscope;                     /* the innermost loop body or block argument, from its { to its } */
static int mcollect_sites;

static int std_decl(u32 d) { return d < decls.n && decls.v[d].mod < mods.n && mods.v[decls.v[d].mod].is_std; }
/* the declaration a call calls: its own, or its callee's */
static u32 called_decl(u32 call) {
	u32 d = node_decl(call);
	if (d == NONE && NK(call) == N_CALL && NA(call) < nodes.n) d = node_decl(NA(call));
	return d < decls.n ? d : NONE;
}
/* is the call std's function named name; none of the names asked for is a builtin, whose lookup is slow */
static int calls_std(u32 call, const char *name) {
	if (call >= nodes.n || (NK(call) != N_CALL && NK(call) != N_DOTCALL) || (node_cfl[call] & C_BUILTIN)) return 0;
	u32 d = called_decl(call);
	return d != NONE && std_decl(d) && !strcmp(str_of(decls.v[d].name), name);
}
static int is_site(u32 call) { return calls_std(call, "Arena.create") || calls_std(call, "Heap.create"); }
/* the marks around an argument: mut x, &mut x, #unsafe, #alloc, *p, x = v */
static u32 unwrap(u32 e) {
	while (e < nodes.n && (NK(e) == N_MARK || NK(e) == N_ADDR || NK(e) == N_UNSAFE || NK(e) == N_ALLOC || NK(e) == N_NAMED || NK(e) == N_DEREF))
		e = NA(e);
	return e;
}
/* the value a local is bound to: by a let or an if let the walk passed, the function's own instance of it */
static u32 bound_value(u32 d) {
	for (u32 i = mlets.n; i >= 2; i -= 2) if (mlets.v[i - 2] == d) return mlets.v[i - 1];
	return NONE;
}
/* the struct type behind the pointers of t */
static TypeId struct_behind(TypeId t) {
	while (t < types.n && t != TYPE_BAD && (TK(t) == TY_PTR || TK(t) == TY_OPT)) t = types.v[t].a;
	return t < types.n && t != TYPE_BAD ? t : NONE;
}
static PMemSource msource(u32 e, int depth);
/* a local's or a global's value: its initializer followed, else what it is */
static PMemSource msource_named(u32 d, u32 at, int depth) {
	PMemSource s = {MR_UNRESOLVED, -1, -1, MF_ITSELF, -1, tok_span(at)};
	u32 init = NONE;
	if (decls.v[d].kind == D_LOCAL) init = bound_value(d);
	else if (decls.v[d].kind == D_STATIC && decls.v[d].node < nodes.n && NK(decls.v[d].node) == N_STATIC) init = NA(decls.v[d].node);
	if (init < nodes.n) s = msource(init, depth + 1);
	if (decls.v[d].kind == D_STATIC && s.root == MR_UNRESOLVED) { s.root = MR_GLOBAL; s.a = d; s.form = MF_ITSELF; }
	s.via = d;   /* the local or global the call reads, not those it was made from */
	return s;
}
/* what the expression e that is passed as memory is made from; locals are followed to their initializer,
 * which a later set does not change */
static PMemSource msource(u32 e, int depth) {
	PMemSource s = {MR_UNRESOLVED, -1, -1, MF_ITSELF, -1, span_none()};
	e = unwrap(e);
	while (e < nodes.n && NK(e) == N_ORELSE) e = unwrap(NA(e));
	if (e >= nodes.n) return s;
	s.at = tok_span(NT(e));
	if (depth > 8) return s;
	switch (NK(e)) {
	case N_IDENT: {
		u32 d = node_ref[e];
		if (d >= decls.n) return s;
		if (decls.v[d].kind == D_PARAM) { s.root = MR_PARAM; s.a = d; return s; }
		if (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_STATIC) return msource_named(d, NT(e), depth);
		return s;
	}
	case N_FIELDX: {
		u32 fi = node_field(e);
		TypeId t = NA(e) < nodes.n ? struct_behind(node_type[NA(e)]) : NONE;
		if (fi == NONE || t == NONE || fi < types.v[t].fields || fi >= types.v[t].fields + types.v[t].count) return s;
		s.root = MR_FIELD; s.a = t; s.b = fi - types.v[t].fields;
		return s;
	}
	case N_CALL: case N_DOTCALL: {
		if (is_site(e)) { s.root = MR_SITE; s.a = e; return s; }
		int form = calls_std(e, "allocator") ? MF_ALLOCATOR : calls_std(e, "temp_begin") ? MF_TEMP : -1;
		if (form < 0 || NK(e) != N_DOTCALL) return s;
		PMemSource inner = msource(NA(e), depth + 1);
		if (inner.root != MR_UNRESOLVED) inner.form = form;
		return inner;
	}
	default: return s;
	}
}
static int reset_kind(u32 call, u32 param) {
	if (param != 0) return MRESET_NONE;
	if (calls_std(call, "free_all")) return MRESET_FREE_ALL;
	if (calls_std(call, "free_everything")) return MRESET_FREE_EVERYTHING;
	if (calls_std(call, "temp_begin")) return MRESET_TEMP_BEGIN;
	return MRESET_NONE;
}
/* a parameter whose written type names Allocator, Arena, Heap or Temp, behind pointers: a generic's or builtin's */
static int written_memory(u32 param) {
	u32 t = NA(param);
	while (t < nodes.n && (NK(t) == N_TY_PTR || NK(t) == N_TY_OPT)) t = NA(t);
	if (t >= nodes.n || NK(t) != N_TY_NAME) return 0;
	u32 rec = NB(t), names = extra.v[rec];
	if (names == 0) return 0;
	const char *n = str_of(extra.v[rec + names]);
	return !strcmp(n, "Allocator") || !strcmp(n, "Arena") || !strcmp(n, "Heap") || !strcmp(n, "Temp");
}
/* the memory arguments of a call: arguments to parameters as check_args pairs them, positional in order after
 * the receiver, named by name, a block to the last parameter */
/* an arena, a heap, an Allocator or a Temp, behind pointers: memory_type without the #alloc function pointers */
static int memory_value(TypeId t) {
	TypeId inner = t;
	while (inner < types.n && inner != TYPE_BAD && (TK(inner) == TY_PTR || TK(inner) == TY_OPT)) inner = types.v[inner].a;
	return inner < types.n && inner != TYPE_BAD && TK(inner) != TY_FNPTR && memory_type(t);
}
/* could the call pass memory: an argument or receiver whose type is memory, or one with no type */
static int may_pass_memory(u32 n) {
	if (NK(n) == N_DOTCALL && NA(n) < nodes.n && NK(NA(n)) != N_TYPEREF) {
		TypeId t = node_type[unwrap(NA(n))];
		if (t == TYPE_BAD || t >= types.n || memory_value(t)) return 1;
	}
	u32 nargs = NB(n) < extra.n ? extra.v[NB(n)] : 0;
	for (u32 i = 0; i < nargs; i++) {
		u32 a = unwrap(extra.v[NB(n) + 1 + i]);
		if (a >= nodes.n || NK(a) == N_BLOCKEXPR) continue;
		TypeId t = node_type[a];
		if (t == TYPE_BAD || t >= types.n || memory_value(t)) return 1;
	}
	return 0;
}
static void mcall(u32 n) {
	if (!may_pass_memory(n)) return;
	u32 d = called_decl(n);
	if (d == NONE || is_site(n)) return;
	Sig *s = (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN) && decls.v[d].aux < sigs.n ? &sigs.v[decls.v[d].aux] : NULL;
	u32 fnode = decls.v[d].node;
	/* a generic's or a builtin's signature has no types to read: its parameters as written */
	int written = !s || (decls.v[d].flags & DF_GENERIC);
	if (written && (fnode >= nodes.n || NK(fnode) != N_FN)) return;
	u32 np = written ? extra.v[NA(fnode) + 1] : s->np;
	if (np > 64) np = 64;
	u32 arg[64];
	for (u32 i = 0; i < np; i++) arg[i] = NONE;
	u32 pos = 0, nargs = NB(n) < extra.n ? extra.v[NB(n)] : 0;
	if (NK(n) == N_DOTCALL && !(NA(n) < nodes.n && NK(NA(n)) == N_TYPEREF) && np) arg[pos++] = NA(n);
	for (u32 i = 0; i < nargs; i++) {
		u32 a = extra.v[NB(n) + 1 + i];
		if (NK(a) == N_NAMED) {
			for (u32 j = 0; j < np; j++) {
				StrId name = written ? TOKSTR(NT(extra.v[extra.v[NA(fnode)] + j])) : sparams.v[s->pstart + j].name;
				if (name == TOKSTR(NT(a))) { arg[j] = NA(a); break; }
			}
			continue;
		}
		if (NK(a) == N_BLOCKEXPR && np) { arg[np - 1] = a; continue; }
		if (pos < np) arg[pos++] = a;
	}
	for (u32 j = 0; j < np; j++) {
		int memory = written ? written_memory(extra.v[extra.v[NA(fnode)] + j]) : memory_value(sparams.v[s->pstart + j].type);
		if (!memory || arg[j] == NONE) continue;
		PMemPass p = {d, j, msource(arg[j], 0), tok_span(NT(n)), mloop, mblock, mtemps.n, reset_kind(n, j), mscope};
		vpush(mpasses, p);
	}
}
/* the cap's text: the first argument, from the ( to the comma or ) at its depth */
static PSpan cap_span(u32 call) {
	u32 t = NT(call);
	while (t < toks.n && toks.v[t].kind != T_LPAREN && toks.v[t].kind != T_NL) t++;
	if (t >= toks.n || toks.v[t].kind != T_LPAREN) return span_none();
	u32 first = t + 1, last = first;
	int depth = 0;
	for (u32 k = first; k < toks.n && toks.v[k].mod == toks.v[t].mod; k++) {
		int kind = toks.v[k].kind;
		if (depth == 0 && (kind == T_COMMA || kind == T_RPAREN)) break;
		if (kind == T_LPAREN || kind == T_LBRACK || kind == T_LBRACE) depth++;
		if (kind == T_RPAREN || kind == T_RBRACK || kind == T_RBRACE) depth--;
		last = k;
	}
	if (last <= t || toks.v[first].kind == T_COMMA || toks.v[first].kind == T_RPAREN) return span_none();
	PSpan s = {toks.v[first].mod, toks.v[first].off, toks.v[last].off + tok_len(last) - toks.v[first].off};
	return s;
}
static void msite(u32 call, int bound, i64 a, i64 b) {
	if (!mcollect_sites) return;
	u32 d = called_decl(call);
	PMemSite s = {call, strstr(str_of(decls.v[d].name), "Heap") ? MK_HEAP : MK_ARENA, pstr_none(), tok_span(NT(call)), cap_span(call),
		mwalked, bound, a, b, mloop, mblock};
	u32 nargs = NB(call) < extra.n ? extra.v[NB(call)] : 0;
	for (u32 i = 0; i < nargs; i++) {
		u32 arg = extra.v[NB(call) + 1 + i];
		if (NK(arg) == N_NAMED && !strcmp(str_of(TOKSTR(NT(arg))), "name") && NA(arg) < nodes.n && NK(NA(arg)) == N_STR) s.name = pstr_c(str_of(NA(NA(arg))));
	}
	vpush(msites, s);
}
static void mwalk(u32 n);
/* walks body, a loop's block or a block argument, as the innermost scope */
static void mwalk_scope(u32 body) {
	PSpan outer = mscope;
	u32 open = body < nodes.n ? NT(body) : NONE;
	if (open < toks.n && toks.v[open].kind == T_LBRACE) {
		u32 close = match_close(open, mods.v[toks.v[open].mod].tok_end);
		PSpan s = {toks.v[open].mod, toks.v[open].off, toks.v[close].off + tok_len(close) - toks.v[open].off};
		mscope = s;
	}
	mwalk(body);
	mscope = outer;
}
static void mwalk_list(u32 first, u32 count) { for (u32 i = 0; i < count; i++) mwalk(extra.v[first + i]); }
/* e, a value that goes where bound says: a site there is bound to it */
static void mwalk_bound(u32 e, int bound, i64 a, i64 b) {
	u32 call = e;
	while (call < nodes.n && (NK(call) == N_ALLOC || NK(call) == N_UNSAFE || NK(call) == N_MARK)) call = NA(call);
	if (call < nodes.n && is_site(call)) { msite(call, bound, a, b); mwalk_list(NB(call) + 1, extra.v[NB(call)]); return; }
	mwalk(e);
}
/* a place set: a local, a global or a field */
static void mwalk_set(u32 place, u32 value) {
	place = unwrap(place);
	if (place < nodes.n && NK(place) == N_IDENT && node_ref[place] < decls.n) {
		u32 d = node_ref[place];
		if (decls.v[d].kind == D_LOCAL) { mwalk_bound(value, MB_LOCAL, d, -1); return; }
		if (decls.v[d].kind == D_STATIC) { mwalk_bound(value, MB_GLOBAL, d, -1); return; }
	}
	if (place < nodes.n && NK(place) == N_FIELDX) {
		u32 fi = node_field(place);
		TypeId t = NA(place) < nodes.n ? struct_behind(node_type[NA(place)]) : NONE;
		mwalk(NA(place));
		if (fi != NONE && t != NONE) { mwalk_bound(value, MB_FIELD, t, fi - types.v[t].fields); return; }
	}
	mwalk(place); mwalk(value);
}
/* the arguments of a struct built field by field: each named one binds a site to its field */
static int builds_struct(u32 call) {
	if (NK(call) == N_ANONLIT) return 1;
	if (NK(call) != N_CALL) return 0;
	return NX(call) == CALL_FIELDS || (NA(call) < nodes.n && NK(NA(call)) == N_TYPEREF && !(node_ref[call] < decls.n));
}
static void mwalk_args(u32 call, u32 first, u32 count) {
	TypeId t = builds_struct(call) ? struct_behind(node_type[call]) : NONE;
	for (u32 i = 0; i < count; i++) {
		u32 a = extra.v[first + i];
		if (a < nodes.n && NK(a) == N_NAMED && t != NONE) {
			StrId name = TOKSTR(NT(a));
			u32 k;
			for (k = 0; k < types.v[t].count; k++) if (tfields.v[types.v[t].fields + k].name == name) break;
			if (k < types.v[t].count) { mwalk_bound(NA(a), MB_FIELD, t, k); continue; }
		}
		if (a < nodes.n && NK(a) == N_BLOCKEXPR) { mblock++; mwalk_scope(a); mblock--; continue; }
		mwalk_bound(a, MB_UNBOUND, -1, -1);
	}
}
static void mwalk(u32 n) {
	if (n >= nodes.n) return;
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_BLOCK: mwalk_list(a, b); return;
	case N_LET: {
		u32 init = a;
		while (init < nodes.n && (NK(init) == N_ALLOC || NK(init) == N_UNSAFE || NK(init) == N_MARK)) init = NA(init);
		u32 d = node_ref[n];
		if (d < decls.n && decls.v[d].kind == D_LOCAL) {
			vpush(mlets, d); vpush(mlets, a);
			mwalk_bound(a, MB_LOCAL, d, -1);
		} else mwalk(a);
		if (calls_std(init, "temp_begin")) vpush(mtemps, TOKSTR(NT(n)));   /* open from the next statement */
		return;
	}
	case N_SET: mwalk_set(a, b); return;
	case N_INDEX: case N_BIN: mwalk(a); mwalk(b); return;
	case N_UN: case N_ADDR: case N_DEREF: case N_MARK: case N_UNSAFE: case N_ALLOC: case N_RETURN: case N_EXPRSTMT: case N_FIELDX: case N_NAMED:
		mwalk(a); return;
	case N_CAST: case N_IS: mwalk(b); return;
	case N_CALL: case N_DOTCALL: {
		if (is_site(n)) msite(n, MB_UNBOUND, -1, -1);
		mcall(n);
		/* temp_end(own t) and temp_keep(own t) close the scope t's temp_begin opened */
		if ((calls_std(n, "temp_end") || calls_std(n, "temp_keep")) && NB(n) < extra.n && extra.v[NB(n)] > 0) {
			u32 arg = unwrap(extra.v[NB(n) + 1]);
			if (arg < nodes.n && NK(arg) == N_IDENT)
				for (u32 i = mtemps.n; i-- > 0;) if (mtemps.v[i] == NA(arg)) { mtemps.v[i] = mtemps.v[--mtemps.n]; break; }
		}
		mwalk(a);
		if (NB(n) < extra.n) mwalk_args(n, b + 1, extra.v[b]);
		return;
	}
	case N_ARRAYLIT: mwalk_list(a, b); return;
	case N_ANONLIT: mwalk_args(n, a, b); return;
	case N_FIXEDLIT: mwalk_list(b + 2, extra.v[b + 1]); return;
	case N_IF: mwalk(a); mwalk(extra.v[b]); mwalk(extra.v[b + 1]); return;
	case N_IFLET:
		if (node_ref[n] < decls.n && decls.v[node_ref[n]].kind == D_LOCAL) { vpush(mlets, node_ref[n]); vpush(mlets, extra.v[a]); }
		mwalk(extra.v[a]); mwalk(extra.v[a + 4]); mwalk(extra.v[a + 1]); mwalk(extra.v[a + 2]); return;
	case N_IFAS: mwalk(AS_LET(n)); mwalk(a); mwalk(extra.v[b + 3]); mwalk(extra.v[b + 1]); mwalk(extra.v[b + 2]); return;
	case N_MATCH: mwalk(AS_LET(n)); mwalk(a); for (u32 i = 0; i < extra.v[b + 1]; i++) mwalk(NA(extra.v[b + 2 + i])); return;
	case N_LOOP: mloop++; mwalk_scope(a); mloop--; return;
	case N_WHILE: mloop++; mwalk(a); mwalk_scope(extra.v[b]); mloop--; return;
	case N_FOR: { u32 nv = extra.v[a]; mwalk(extra.v[a + 1 + nv]); mloop++; mwalk_scope(extra.v[a + 2 + nv]); mloop--; return; }
	case N_ORELSE: mwalk(a); mwalk(extra.v[b + 2]); return;
	case N_BLOCKEXPR: mwalk(extra.v[a + 1 + extra.v[a]]); return;
	default: return;
	}
}
/* the body of a function or the initializer of a global; 0 for anything else, a generic or a builtin */
static int mwalk_decl(u32 d) {
	if (d >= decls.n || (decls.v[d].flags & DF_GENERIC)) return 0;
	u32 node = decls.v[d].node;
	if (node >= nodes.n) return 0;
	mwalked = d; mloop = 0; mblock = 0; mtemps.n = 0; mlets.n = 0; mscope = span_none();
	if (decls.v[d].kind == D_FN && NK(node) == N_FN) { mwalk(extra.v[NA(node) + 3]); return 1; }
	if (decls.v[d].kind == D_STATIC && NK(node) == N_STATIC) {
		if (NF(node) & F_DISCARD) mwalk(NA(node));
		else mwalk_bound(NA(node), MB_GLOBAL, d, -1);
		return 1;
	}
	return 0;
}
i64 pc_memory_sites(void) {
	msites.n = 0;
	if (!checked) return 0;
	mcollect_sites = 1;
	u32 n = mpasses.n;
	for (u32 d = 0; d < decls.n; d++) if (!std_decl(d)) mwalk_decl(d);
	mpasses.n = n;   /* the walk found passes too: keep the list pc_memory_passes made last */
	mcollect_sites = 0;
	return msites.n;
}
PMemSite pc_memory_site(i64 i) {
	PMemSite none = {-1, -1, {"", -1}, {-1, 0, 0}, {-1, 0, 0}, -1, MB_UNBOUND, -1, -1, 0, 0};
	return i >= 0 && i < msites.n ? msites.v[i] : none;
}
i64 pc_memory_passes(i64 d) {
	mpasses.n = 0;
	if (!checked || !is_decl(d)) return 0;
	mwalk_decl((u32)d);
	return mpasses.n;
}
PMemPass pc_memory_pass(i64 i) {
	PMemPass none = {-1, -1, {MR_UNRESOLVED, -1, -1, MF_ITSELF, -1, {-1, 0, 0}}, {-1, 0, 0}, 0, 0, 0, MRESET_NONE, {-1, 0, 0}};
	return i >= 0 && i < mpasses.n ? mpasses.v[i] : none;
}
