/* The compiler as a library, for an editor's language server: load a program, check it, then ask.
 *
 * One session at a time, in the compiler's own global tables: pc_load starts over. Numbers are int64 and
 * strings are { ptr, len } so a pomarlang program can call it through extern (tools/pomarc/pomarc.pmr).
 * Positions are byte offsets into a file's text; a file is an index, 0 .. pc_file_count(). Ids of
 * nodes, declarations and types are valid until the next pc_load, -1 is none. A string the library
 * builds (a doc comment, a signature, a type's name, formatted text) lives until four more have been built;
 * the others (paths, names, messages) until the next pc_load. */
#include "load.h"
#include <stdint.h>

typedef int64_t i64;
typedef struct { const char *ptr; i64 len; } PStr;
typedef struct { i64 file, off, len; } PSpan;
typedef struct { i64 file, off, len, kind; } PDiag;

int fmt_text(const char *src, u32 len, char **res, u32 *res_len);

static int ready, loaded, checked;
static char root_dir[8192];
static u32 *tok_first_node, *tok_nodes;   /* per token, the nodes with that token: [tok_first_node[t], tok_first_node[t + 1]) */
static u32 *call_of;                      /* per node, the call whose callee it is */
static u32 *tok_decl;                     /* per token, the declaration it names */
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
static int is_type(i64 t) { return t > 0 && t < types.n; }

/* ---- the session ---- */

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
void pc_overlay(const u8 *path, i64 pn, const u8 *text, i64 tn) { char *p = cstr(path, pn); load_overlay(p, (const char *)text, (u32)tn); free(p); }
/* the text an overlay gives path; none without one */
PStr pc_overlay_text(const u8 *path, i64 pn) {
	char *p = cstr(path, pn);
	u32 len = 0;
	const char *t = load_overlay_text(p, &len);
	free(p);
	return t ? pstr(t, len) : pstr_none();
}
void pc_overlay_drop(const u8 *path, i64 pn) { char *p = cstr(path, pn); load_overlay_drop(p); free(p); }

static void drop_indexes(void) {
	free(tok_first_node); free(tok_nodes); free(call_of); free(tok_decl);
	tok_first_node = tok_nodes = call_of = tok_decl = NULL;
}
void pc_reset(void) {
	check_reset(); types_reset(); parse_reset(); lex_reset(); load_reset(); diag_reset();
	drop_indexes();
	loaded = checked = 0;
	ready = 1;   /* types_reset made the fixed types */
}

/* lex and parse the module of root (a file path) and everything it imports; the number of errors */
i64 pc_load(const u8 *root, i64 n) {
	if (!ready) { types_init(); ready = 1; } else pc_reset();
	diag_collect = 1; load_lenient = 1; check_need_main = 0;
	char *file = cstr(root, n);
	if (import_dir[0]) snprintf(root_dir, sizeof root_dir, "%s", import_dir);
	else { char *d = dir_of(file); snprintf(root_dir, sizeof root_dir, "%s", d); free(d); }
	jmp_buf jb; diag_bail = &jb;
	if (!setjmp(jb) && !load_root(file)) {
		test_load = 0;
		load_prelude();
		load_imports(root_dir);
		loaded = 1;
	}
	diag_bail = NULL; test_load = 0;
	free(file);
	return n_errors;
}

/* check what pc_load loaded, errors and all; the number of errors */
i64 pc_check(void) {
	if (!loaded || checked) return n_errors;
	jmp_buf jb; diag_bail = &jb;
	if (!setjmp(jb) && !load_order()) check_program();
	diag_bail = NULL;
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
	tok_decl = xrealloc(NULL, sizeof(u32) * (nt + 1));
	memset(tok_decl, 0xff, sizeof(u32) * (nt + 1));
	for (u32 d = 0; d < decls.n; d++) if (decls.v[d].tok < nt && tok_decl[decls.v[d].tok] == NONE) tok_decl[decls.v[d].tok] = d;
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
	r.file = d->file == NONE ? -1 : d->file; r.off = d->off; r.len = d->len; r.kind = d->kind;
	return r;
}
PStr pc_diag_msg(i64 i) { return i >= 0 && i < diags.n ? pstr_c(diags.v[i].msg) : pstr_none(); }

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
	int d = module_lookup(m, name);
	if (d >= 0) return (u32)d;
	u32 pm[5] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod};
	for (int i = 0; i < 5 && prelude; i++) if (pm[i] != NONE && (d = module_lookup(pm[i], name)) >= 0) return (u32)d;
	return NONE;
}

/* the declaration a node stands for, or NONE: a name, a call, a dot-call, a builtin's std declaration */
static u32 node_decl(u32 n) {
	if (n >= nodes.n) return NONE;
	if (node_cfl[n] & C_BUILTIN) return builtin_decl_of_call(n);
	u32 r = node_ref[n];
	if (r < decls.n && !(node_cfl[n] & C_FNCALL)) return r;
	if (call_of && call_of[n] != NONE) { u32 d = node_decl(call_of[n]); if (d != NONE) return d; }
	if (NK(n) == N_TYPEREF && NA(n) < nodes.n) return node_decl(NA(n));
	if (NK(n) == N_TY_NAME) {
		TypeId t = node_type[n];
		if (t != T_BAD_ID && t < types.n && types.v[t].decl != NONE && !(types.v[t].flags & TF_VARIANT)) return types.v[t].decl;
		/* a type in a signature keeps no type: look its name up as the checker would */
		u32 unit = mods.v[toks.v[NT(n)].mod].unit;
		u32 in = unit;
		if (NA(n) != NONE) { int imp = module_lookup(unit, NA(n)); in = imp >= 0 && decls.v[imp].kind == D_IMPORT ? decls.v[imp].aux : NONE; }
		StrId name = extra.v[NB(n) + 1];
		return in == NONE ? NONE : name_in(in, name, in == unit);
	}
	return NONE;
}

/* the field a field access names: its index in tfields, or NONE */
static u32 node_field(u32 n) {
	if (n >= nodes.n || NK(n) != N_FIELDX || NA(n) >= nodes.n) return NONE;
	TypeId t = node_type[NA(n)];
	while (t < types.n && types.v[t].kind == TY_PTR) t = types.v[t].a;
	if (t == T_BAD_ID || t >= types.n) return NONE;
	StrId name = TOKSTR(NT(n));
	for (u32 i = 0; i < types.v[t].count; i++) if (tfields.v[types.v[t].fields + i].name == name) return types.v[t].fields + i;
	return NONE;
}

static int node_score(u32 n) {
	int s = 0;
	if (node_decl(n) != NONE || node_field(n) != NONE) s += 4;
	if (node_type[n] != T_BAD_ID) s += 2;
	return s;
}

/* the node at off: of the nodes on that token, the one that resolves to the most */
i64 pc_node_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	if (t == NONE) return -1;
	u32 best = NONE; int bs = -1;
	for (u32 k = tok_first_node[t]; k < tok_first_node[t + 1]; k++) {
		u32 n = tok_nodes[k];
		int s = node_score(n);
		if (s > bs) { bs = s; best = n; }
	}
	return best == NONE ? -1 : (i64)best;
}
/* the token at off, for a name with no node (a declaration's name): its span */
PSpan pc_token_at(i64 f, i64 off) { return tok_span(tok_at(f, off)); }

i64 pc_node_kind(i64 n) { return n >= 0 && n < nodes.n ? NK(n) : -1; }
PSpan pc_node_span(i64 n) { return n >= 0 && n < nodes.n ? tok_span(NT(n)) : span_none(); }
i64 pc_node_type(i64 n) { return n >= 0 && n < nodes.n && node_type[n] != T_BAD_ID && node_type[n] < types.n ? node_type[n] : -1; }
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
/* the declaration the name at off stands for: a declaration's own name, a use of one, a module
   qualifier (its import), a type name */
i64 pc_decl_at(i64 f, i64 off) {
	if (!checked) return -1;
	u32 t = tok_at(f, off);
	if (t == NONE) return -1;
	if (tok_decl[t] != NONE) return tok_decl[t];
	i64 n = pc_node_at(f, off);
	if (n >= 0) { i64 d = pc_node_decl(n); if (d >= 0) return d; }
	int k = toks.v[t].kind;
	if (k != T_IDENT && k != T_TIDENT) return -1;
	u32 unit = mods.v[f].unit;
	if (k == T_IDENT && t + 1 < toks.n && toks.v[t + 1].kind == T_COLONCOLON) {   /* mod::name */
		int d = module_lookup(unit, TOKSTR(t));
		return d >= 0 ? d : -1;
	}
	u32 d = name_in(unit, TOKSTR(t), 1);
	return d == NONE ? -1 : (i64)d;
}

/* ---- types ---- */

i64 pc_type_count(void) { return types.n; }
PStr pc_type_str(i64 t);
i64 pc_type_kind(i64 t) { return is_type(t) ? types.v[t].kind : -1; }
i64 pc_type_decl(i64 t) { return is_type(t) && types.v[t].decl != NONE ? (i64)types.v[t].decl : -1; }
/* what a pointer points to, the inner type of ?T, an array's element, the ok type of a result: types.a */
i64 pc_type_inner(i64 t) { return is_type(t) && types.v[t].a != NONE && types.v[t].a < types.n ? (i64)types.v[t].a : -1; }
static TypeId deref(i64 t) { while (is_type(t) && types.v[t].kind == TY_PTR) t = types.v[t].a; return is_type(t) ? (TypeId)t : NONE; }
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
PStr pc_decl_name(i64 d) { return is_decl(d) ? pstr_c(str_of(decls.v[d].name)) : pstr_none(); }
i64 pc_decl_module(i64 d) { return is_decl(d) && decls.v[d].mod < mods.n ? (i64)decls.v[d].mod : -1; }
PSpan pc_decl_span(i64 d) { return is_decl(d) ? tok_span(decls.v[d].tok) : span_none(); }
i64 pc_decl_type(i64 d) { return is_decl(d) && is_type(decls.v[d].type) ? (i64)decls.v[d].type : -1; }
/* an import's module */
i64 pc_decl_import(i64 d) { return is_decl(d) && decls.v[d].kind == D_IMPORT && decls.v[d].aux < mods.n ? (i64)decls.v[d].aux : -1; }
static Sig *decl_sig(i64 d) {
	if (!is_decl(d) || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN) || decls.v[d].aux >= sigs.n) return NULL;
	return &sigs.v[decls.v[d].aux];
}
/* a function's parameters and result, once its signature is resolved (not for a generic one: -1) */
i64 pc_decl_param_count(i64 d) { Sig *s = decl_sig(d); return s ? s->np : -1; }
PStr pc_decl_param_name(i64 d, i64 i) { Sig *s = decl_sig(d); return s && i >= 0 && i < s->np ? pstr_c(str_of(sparams.v[s->pstart + i].name)) : pstr_none(); }
i64 pc_decl_param_type(i64 d, i64 i) { Sig *s = decl_sig(d); return s && i >= 0 && i < s->np && is_type(sparams.v[s->pstart + i].type) ? (i64)sparams.v[s->pstart + i].type : -1; }
i64 pc_decl_ret(i64 d) { Sig *s = decl_sig(d); return s && is_type(s->ret) ? (i64)s->ret : -1; }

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
i64 pc_found(i64 i) { return i >= 0 && i < found.n ? found.v[i] : -1; }

/* the declarations at the top of a module (all its files): functions, types, globals, imports */
i64 pc_module_decls(i64 m) {
	found.n = 0;
	if (m < 0 || m >= mods.n) return 0;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->mod != m || (dd->flags & DF_INSTANCE)) continue;
		if (dd->kind == D_FN || dd->kind == D_EXTERN || dd->kind == D_TYPE || dd->kind == D_STATIC || dd->kind == D_IMPORT) vpush(found, d);
	}
	return found.n;
}
/* the prelude modules, whose names every module sees: str, array, map, string, core */
i64 pc_prelude_modules(void) {
	found.n = 0;
	u32 pm[5] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod};
	for (int i = 0; i < 5; i++) if (pm[i] != NONE) vpush(found, pm[i]);
	return found.n;
}

/* every place that names the same declaration as d, its own name first: a generic's instances and a
   local seen again in an instance or an inline expansion count as d, since they share its name token */
i64 pc_refs(i64 d) {
	found.n = 0;
	if (!checked || !is_decl(d)) return 0;
	u32 key = decls.v[d].tok;
	if (key >= toks.n) return 0;
	vpush(found, key);
	int builtin = (decls.v[d].flags & DF_BUILTIN) != 0;
	for (u32 n = 0; n < nodes.n; n++) {
		/* the std declaration of a builtin call costs a search: only for a builtin's references */
		if ((node_cfl[n] & C_BUILTIN) && (!builtin || node_ref[n] != decls.v[d].aux2)) continue;
		u32 r = node_decl(n);
		if (r == NONE || decls.v[r].tok != key || NT(n) == key) continue;
		/* a call's node and its callee's carry the same name: keep the name's token */
		u32 t = NK(n) == N_CALL && NA(n) < nodes.n ? NT(NA(n)) : NT(n);
		int dup = 0;
		for (u32 i = 0; i < found.n && !dup; i++) dup = found.v[i] == t;
		if (!dup) vpush(found, t);
	}
	return found.n;
}
/* a token from pc_found, as a span */
PSpan pc_tok_span(i64 t) { return t >= 0 && t < toks.n ? tok_span((u32)t) : span_none(); }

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
static int local_visible(u32 t, u32 at) {
	Module *m = &mods.v[toks.v[t].mod];
	u32 first = m->tok_first, end = m->tok_end;
	u32 p = t;
	while (p > first && (toks.v[p - 1].kind == T_MUT || toks.v[p - 1].kind == T_OWN)) p--;
	int after_let = p > first && toks.v[p - 1].kind == T_LET;
	u32 q = t + 1;
	while (q < end && (toks.v[q].kind == T_COMMA || toks.v[q].kind == T_IDENT || toks.v[q].kind == T_MUT || toks.v[q].kind == T_OWN)) q++;
	int block_param = q < end && toks.v[q].kind == T_FATARROW;
	u32 open;
	if (after_let || block_param) open = enclosing_brace(t, first);
	else {
		/* the first { after the name, outside brackets: a for's or an if let's body, a function's body */
		int depth = 0; open = NONE;
		for (u32 i = t + 1; i < end; i++) {
			int kind = toks.v[i].kind;
			if (kind == T_LPAREN || kind == T_LBRACK) depth++;
			else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
			else if (kind == T_LBRACE && depth <= 0) { open = i; break; }   /* a parameter starts inside the ( */
		}
	}
	if (open == NONE) return 0;
	return at > t && at <= match_close(open, end);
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

/* a function whose first parameter takes t (or a pointer to it): t.f() calls it */
static int takes_first(u32 d, TypeId t) {
	Decl *dd = &decls.v[d];
	if (dd->kind != D_FN || (dd->flags & DF_INSTANCE)) return 0;
	u32 rec = NA(dd->node);
	if (dd->node >= nodes.n || extra.v[rec + 1] == 0) return 0;
	Sig *s = decl_sig(d);
	if (s && !(dd->flags & DF_GENERIC) && s->np) {
		TypeId p = sparams.v[s->pstart].type;
		while (p < types.n && types.v[p].kind == TY_PTR) p = types.v[p].a;
		if (p == t) return 1;
		if (p == T_STR_ID && types.v[t].kind == TY_STRING) return 1;   /* a String passes as a Str: t.trim() */
		if (p < types.n && types.v[p].decl != NONE && types.v[p].decl == types.v[t].decl && types.v[t].kind != TY_PTR) return 1;
		return 0;
	}
	/* a generic or builtin function: the name its first parameter's type is spelt with */
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (pn < nodes.n && NK(pn) == N_TY_PTR) pn = NA(pn);
	if (pn >= nodes.n || NK(pn) != N_TY_NAME) return 0;
	const char *want = str_of(extra.v[NB(pn) + 1]);
	const char *have = NULL;
	switch (types.v[t].kind) {
	case TY_ARRAY: return !strcmp(want, "Array") || !strcmp(want, "Slice");
	case TY_SLICE: have = "Slice"; break;
	case TY_MAP: have = "Map"; break;
	case TY_STR: have = "Str"; break;
	case TY_STRING: return !strcmp(want, "String") || !strcmp(want, "Str");
	case TY_POOL: have = "Pool"; break;
	case TY_HANDLE: have = "Handle"; break;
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
		int where = mine || dd->mod == tm || dd->mod == prelude_mod || dd->mod == prelude_array_mod || dd->mod == prelude_map_mod
			|| dd->mod == prelude_string_mod || dd->mod == prelude_core_mod;
		if (!where || (!mine && !(dd->flags & DF_PUB))) continue;
		if (takes_first(d, b)) vpush(found, d);
	}
	return found.n;
}

PStr pc_type_str(i64 t) {
	if (!is_type(t)) return pstr_none();
	const char *ts = type_str((TypeId)t);
	sb_reset(); sb_add(ts, strlen(ts));
	return sb_str();
}

/* ---- formatting ---- */

/* src formatted as pomar fmt would; the length is -1 when it does not parse or cannot be formatted */
/* ---- the tokens of a file, for an editor's highlighting ---- */

/* What each token is, for semantic highlighting: SEM_* and the SM_* bits. Comments, which the lexer
 * drops, come back from the gaps between tokens; punctuation and newlines are SEM_NONE. */
enum { SEM_NONE = -1, SEM_NAMESPACE, SEM_TYPE, SEM_VARIANT, SEM_FUNCTION, SEM_METHOD, SEM_PARAM, SEM_VAR,
	SEM_FIELD, SEM_KEYWORD, SEM_STRING, SEM_NUMBER, SEM_COMMENT, SEM_OPERATOR, SEM_DIRECTIVE, SEM_TPARAM };
enum { SM_DECL = 1, SM_READONLY = 2, SM_STATIC = 4, SM_STD = 8, SM_MUT = 16 };
typedef struct { i64 off, len, sem, mods; } PToken;
static VEC(PToken) ftoks;

static int decl_sem(u32 d, u32 t, i64 *mm) {
	Decl *dd = &decls.v[d];
	if (dd->mod < mods.n && mods.v[dd->mod].is_std) *mm |= SM_STD;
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
		if (NK(best) == N_TY_NAME && ty < types.n && ty != T_BAD_ID) {
			if (types.v[ty].kind == TY_TPARAM) return SEM_TPARAM;
			return (types.v[ty].flags & TF_VARIANT) ? SEM_VARIANT : SEM_TYPE;
		}
	}
	/* what checking never reached (a generic body no one instantiates), by its looks */
	if (toks.v[t].kind == T_TIDENT) {
		if (after_dot) return SEM_VARIANT;
		u32 unit = mods.v[toks.v[t].mod].unit;
		return name_in(unit, TOKSTR(t), 1) == NONE ? SEM_TPARAM : SEM_TYPE;   /* a name no module declares: a type parameter */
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
	u8 *is_field = xcalloc((size_t)toks.n + 1);   /* the names of fields where their types declare them */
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
		else if (k.kind == T_DIRECTIVE) sem = SEM_DIRECTIVE;
		else if (k.kind >= T_INT_T && k.kind <= T_BOOL_T) { sem = SEM_TYPE; mods_ |= SM_STD; }
		else if (k.kind >= T_KW_FIRST && k.kind < T_COUNT) {
			sem = (k.kind == T_AND || k.kind == T_OR || k.kind == T_NOT) ? SEM_OPERATOR : SEM_KEYWORD;
			if (k.kind == T_MUT || k.kind == T_SET || k.kind == T_OWN) mods_ |= SM_MUT;   /* the keywords that write or give away */
		}
		else if (k.kind >= T_PLUS && k.kind <= T_TILDE && k.kind != T_EQ) sem = SEM_OPERATOR;
		if (k.kind == T_NL || len == 0) continue;
		PToken p = {k.off, len, sem, mods_};
		vpush(ftoks, p);
	}
	comments_in(m->src, at, m->src_len);
	free(is_field);
	return ftoks.n;
}
PToken pc_token(i64 i) {
	PToken none = {0, 0, SEM_NONE, 0};
	return i >= 0 && i < ftoks.n ? ftoks.v[i] : none;
}

/* ---- a file on the side ---- */

/* The top-level declarations of src, which need not be loaded: kind (D_FN, D_EXTERN, D_TYPE, D_STATIC),
 * the name's offset and length, pub or not. Lexed and parsed on the side and taken back off, like pc_fmt,
 * so a loaded program stays as it was. For an editor's search through files no program imports. */
typedef struct { i64 kind, off, len, pub; } POutline;
static VEC(POutline) outline;

i64 pc_outline(const u8 *src, i64 n) {
	outline.n = 0;
	if (!ready) { types_init(); ready = 1; }
	u32 ntoks = toks.n, nvals = tok_val.n, nnums = nums.n, nmods = mods.n, nerr = n_errors, ndiag = diags.n, nn, ne, ng;
	parse_marks(&nn, &ne, &ng);
	int collect = diag_collect, pu = parsed_use;
	jmp_buf *bail = diag_bail;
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
			case N_STRUCT: case N_UNION: case N_ERROR: case N_ERRSET: kind = D_TYPE; break;
			case N_STATIC: kind = D_STATIC; break;
			}
			if (kind < 0 || NT(x) >= toks.n) continue;
			POutline o = {kind, toks.v[NT(x)].off, tok_len(NT(x)), (NF(x) & F_PUB) != 0};
			vpush(outline, o);
		}
	}
	diag_bail = bail;
	for (u32 i = nmods; i < mods.n; i++) { free(mods.v[i].src); free(mods.v[i].path); free(mods.v[i].line_start); }
	mods.n = nmods; toks.n = ntoks; tok_val.n = nvals; nums.n = nnums;
	parse_truncate(nn, ne, ng);
	parsed_use = pu;
	for (u32 i = ndiag; i < diags.n; i++) free(diags.v[i].msg);
	diags.n = ndiag; n_errors = nerr; diag_collect = collect;
	return outline.n;
}
POutline pc_outline_item(i64 i) {
	POutline none = {-1, 0, 0, 0};
	return i >= 0 && i < outline.n ? outline.v[i] : none;
}

PStr pc_fmt(const u8 *src, i64 n) {
	char *res; u32 rn;
	if (fmt_text((const char *)src, (u32)n, &res, &rn)) return pstr_none();
	sb_reset(); sb_add(res, rn); free(res);
	return sb_str();
}
