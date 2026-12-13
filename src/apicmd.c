/* pomar api: a module's surface, its pub declarations with their signatures and doc comments.
 * Parse only, no checking: a module with type errors still lists. */
#include "load.h"
#include "apicmd.h"
#include "os.h"
#ifndef _MSC_VER
#include <unistd.h>
#endif

static int show_all;   /* --all: private declarations too */

/* ---- text buffers ---- */
typedef VEC(char) Buf;
static void badd(Buf *b, const char *s, size_t n) { vgrow(*b, (u32)n + 1); memcpy(b->v + b->n, s, n); b->n += (u32)n; b->v[b->n] = 0; }
static void bstr(Buf *b, const char *s) { badd(b, s, strlen(s)); }
static void bclear(Buf *b) { b->n = 0; badd(b, "", 0); }

/* ---- doc comments: the // lines above a declaration ---- */
static int is_doc_decl(u32 n) {
	int k = NK(n);
	return k == N_FN || k == N_EXTERN || k == N_STRUCT || k == N_ENUM || k == N_ERROR || k == N_ERRSET ||
		(k == N_STATIC && !(NF(n) & F_DISCARD));
}

/* the start of the line before the line starting at ls; -1 at the top */
static i64 line_above(const char *s, i64 ls) {
	if (ls <= 0) return -1;
	i64 b = ls - 1;
	while (b > 0 && s[b - 1] != '\n') b--;
	return b;
}
static const char *skip_ws(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static int is_comment_line(const char *s, i64 b) { const char *p = skip_ws(s + b); return p[0] == '/' && p[1] == '/'; }
/* whether the line at b starts a declaration: fn, let, struct, enum, error or extern */
static int is_decl_line(const char *s, i64 b) {
	const char *p = skip_ws(s + b);
	if (!strncmp(p, "pub ", 4)) p += 4;
	while (*p == '#') { while (*p && *p != ' ' && *p != '\n') p++; p = skip_ws(p); }
	if (!strncmp(p, "own ", 4)) p += 4;
	static const char *kw[] = {"fn ", "let ", "struct ", "enum ", "error ", "extern "};
	for (int i = 0; i < 6; i++) if (!strncmp(p, kw[i], strlen(kw[i]))) return 1;
	return 0;
}
/* a declaration that starts and ends on the line at b */
static int is_oneline_decl(const char *s, i64 b) {
	if (!is_decl_line(s, b)) return 0;
	int depth = 0;
	for (const char *p = s + b; *p && *p != '\n'; p++) depth += *p == '{' || *p == '(' || *p == '[' ? 1 : *p == '}' || *p == ')' || *p == ']' ? -1 : 0;
	return depth == 0;
}

/* the // lines right above the line starting at ls, without their //, one per line. A declaration with
   none right under a one-line declaration takes its doc: one comment serves a block of them */
static void doc_at(const char *s, i64 ls, Buf *out) {
	bclear(out);
	i64 first = ls;
	for (i64 b; (b = line_above(s, first)) >= 0 && is_comment_line(s, b);) first = b;
	if (first == ls) {
		i64 b = line_above(s, ls);
		if (b >= 0 && is_oneline_decl(s, b)) doc_at(s, b, out);
		return;
	}
	for (i64 p = first; p < ls;) {
		const char *k = skip_ws(s + p) + 2;
		if (*k == ' ') k++;
		const char *e = k;
		while (*e && *e != '\n') e++;
		if (e > k && e[-1] == '\r') e--;
		if (out->n) badd(out, "\n", 1);
		badd(out, k, (size_t)(e - k));
		while (s[p] && s[p] != '\n') p++;
		p++;
	}
}

/* ---- signatures: how a declaration reads ---- */
/* the start of the line of token t */
static i64 line_of(u32 t) {
	const char *s = mods.v[toks.v[t].mod].src;
	i64 b = toks.v[t].off;
	while (b > 0 && s[b - 1] != '\n') b--;
	return b;
}

/* src[a, b) on one line: runs of white space are one space, // comments dropped */
static void add_flat(Buf *out, const char *src, u32 a, u32 b) {
	int sp = 0;
	for (u32 i = a; i < b; i++) {
		char c = src[i];
		if (c == '/' && i + 1 < b && src[i + 1] == '/') { while (i < b && src[i] != '\n') i++; sp = 1; continue; }
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { sp = 1; continue; }
		/* a header split over lines reads as one: f(a, b), not f( a, b, ) */
		if ((c == ')' || c == ']') && out->n && out->v[out->n - 1] == ',') out->v[--out->n] = 0;
		else if (sp && out->n && c != ')' && c != ']' && out->v[out->n - 1] != ' ' && out->v[out->n - 1] != '(' && out->v[out->n - 1] != '[')
			badd(out, " ", 1);
		sp = 0;
		/* a string or a char literal goes out as written: the // of a default like "http://x" is text */
		u32 e = i;
		if (c == '"' && i + 2 < b && src[i + 1] == '"' && src[i + 2] == '"') {
			e = i + 3;
			while (e + 2 < b && !(src[e] == '"' && src[e + 1] == '"' && src[e + 2] == '"')) e++;
			e = e + 2 < b ? e + 2 : b - 1;
		} else if (c == '"' || (c == '\'' && i > a && src[i - 1] == 'c')) {
			for (e = i + 1; e < b && src[e] != c && src[e] != '\n'; e++) if (src[e] == '\\' && e + 1 < b) e++;
			if (e >= b || src[e] == '\n') e = i;   /* not closed on its line: only the quote */
		}
		badd(out, src + i, e - i + 1);
		i = e;
	}
}

/* how a declaration reads: its header as written, up to the body's { or the end of the line. A type's
   body follows on the same line: fields (the pub ones, without --all) and variants */
static void signature(u32 n, Buf *out) {
	bclear(out);
	u32 t = NT(n);
	Module *m = &mods.v[toks.v[t].mod];
	u32 b = (u32)line_of(t), e = m->src_len, k = t;
	int depth = 0;
	for (; k < m->tok_end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN || kind == T_LBRACK) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
		else if (depth <= 0 && (kind == T_LBRACE || kind == T_NL || kind == T_EOF)) { e = toks.v[k].off; break; }
	}
	while (e > b && (m->src[e - 1] == ' ' || m->src[e - 1] == '\t')) e--;
	add_flat(out, m->src, b, e);
	int kind = NK(n);
	if (k >= m->tok_end || toks.v[k].kind != T_LBRACE || (kind != N_STRUCT && kind != N_ENUM && kind != N_ERROR)) return;
	/* the body: pieces between commas and line ends at depth 1 */
	bstr(out, " {");
	int any = 0, hidden = 0;
	depth = 0;
	u32 p0 = NONE;
	for (k = k + 1; k < m->tok_end; k++) {
		int tk = toks.v[k].kind;
		int end = depth == 0 && (tk == T_COMMA || tk == T_NL || tk == T_RBRACE);
		if (!end) {
			if (tk == T_LPAREN || tk == T_LBRACK || tk == T_LBRACE) depth++;
			else if (tk == T_RPAREN || tk == T_RBRACK || tk == T_RBRACE) depth--;
			if (p0 == NONE) p0 = k;
			continue;
		}
		if (p0 != NONE) {
			u32 first = p0;
			int pub = toks.v[p0].kind == T_PUB;
			if (kind == N_STRUCT && !show_all && !pub) hidden = 1;
			else {
				if (kind == N_STRUCT && !show_all) first = p0 + 1;   /* every field shown is pub: drop the word */
				bstr(out, any ? ", " : " ");
				add_flat(out, m->src, toks.v[first].off, toks.v[k - 1].off + tok_len(k - 1));
				any = 1;
			}
			p0 = NONE;
		}
		if (tk == T_RBRACE) break;
	}
	if (hidden) bstr(out, any ? ", .." : " ..");
	bstr(out, " }");
}

/* the struct and enum names declared in the module shown */
static StrId *mod_types;
static u32 mod_types_n, mod_types_cap;
static int is_mod_type(const char *name, size_t n) {
	for (u32 i = 0; i < mod_types_n; i++) { const char *t = str_of(mod_types[i]); if (strlen(t) == n && !memcmp(t, name, n)) return 1; }
	return 0;
}

/* a #builtin constructor reads as it is called: with_cap[T](cap: int) -> Array[T] is Array[T].with_cap(cap: int) -> Array[T].
   One named with_cap, with_len, from_ptr or make, returning a type of this module that no parameter has */
static int ctor_form(Buf *sig) {
	const char *p = sig->v;
	int unsafe = 0;
	if (!strncmp(p, "pub ", 4)) p += 4;
	if (!strncmp(p, "#unsafe ", 8)) { p += 8; unsafe = 1; }
	if (strncmp(p, "#builtin fn ", 12)) return 0;
	p += 12;
	const char *name = p;
	while (*p && *p != '[' && *p != '(') p++;
	size_t nl = (size_t)(p - name);
	static const char *ctors[] = {"with_cap", "with_len", "from_ptr", "make"};
	int known = 0;
	for (int i = 0; i < 4; i++) if (strlen(ctors[i]) == nl && !memcmp(ctors[i], name, nl)) known = 1;
	if (!known) return 0;
	if (*p == '[') { while (*p && *p != ']') p++; if (*p) p++; }
	if (*p != '(') return 0;
	const char *params = p;
	int depth = 0;
	for (; *p; p++) { if (*p == '(' || *p == '[') depth++; else if (*p == ')' || *p == ']') { if (--depth == 0) break; } }
	if (*p != ')') return 0;
	const char *pend = p + 1;
	if (strncmp(pend, " -> ", 4)) return 0;
	const char *ret = pend + 4, *rh = ret;
	while (*rh && *rh != '[' && *rh != '(' && *rh != ' ') rh++;
	if (!is_mod_type(ret, (size_t)(rh - ret))) return 0;
	/* a parameter of the type itself: a function on a value, not a constructor */
	for (const char *q = params; q < pend; q++) {
		if (q > params && (q[-1] == ' ' || q[-1] == '*') && !strncmp(q, ret, (size_t)(rh - ret)) &&
				!((q[rh - ret] >= 'a' && q[rh - ret] <= 'z') || (q[rh - ret] >= 'A' && q[rh - ret] <= 'Z'))) return 0;
	}
	static Buf out;
	bclear(&out);
	if (unsafe) bstr(&out, "#unsafe ");
	bstr(&out, ret);
	badd(&out, ".", 1);
	badd(&out, name, nl);
	badd(&out, params, (size_t)(pend - params));
	bstr(&out, " -> ");
	bstr(&out, ret);
	bclear(sig);
	bstr(sig, out.v);
	return 1;
}

/* ---- what a doc says: panics, the first sentence ---- */
/* a fn whose body calls panic or assert and whose doc has no panics: line; one returning Never is exempt,
   it ends the program anyway */
static int undocumented_panic(u32 n, const char *doc) {
	if (NK(n) != N_FN) return 0;
	for (const char *l = doc; *l;) {
		if (!strncmp(l, "panics:", 7)) return 0;
		const char *e = strchr(l, '\n');
		l = e ? e + 1 : l + strlen(l);
	}
	Module *m = &mods.v[toks.v[NT(n)].mod];
	u32 k = NT(n);
	int depth = 0;
	for (; k < m->tok_end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LPAREN || kind == T_LBRACK) depth++;
		else if (kind == T_RPAREN || kind == T_RBRACK) depth--;
		else if (depth <= 0 && kind == T_TIDENT && !strcmp(str_of(TOKSTR(k)), "Never")) return 0;
		else if (depth <= 0 && (kind == T_LBRACE || kind == T_NL || kind == T_EOF)) break;
	}
	if (k >= m->tok_end || toks.v[k].kind != T_LBRACE) return 0;   /* #builtin, extern: no body */
	depth = 0;
	for (; k < m->tok_end; k++) {
		int kind = toks.v[k].kind;
		if (kind == T_LBRACE) depth++;
		else if (kind == T_RBRACE) { if (--depth == 0) break; }
		else if (kind == T_IDENT && k + 1 < m->tok_end && toks.v[k + 1].kind == T_LPAREN) {
			const char *s = str_of(TOKSTR(k));
			if (!strcmp(s, "panic") || !strcmp(s, "assert")) return 1;
		}
	}
	return 0;
}

static int is_tagged(const char *line) { return !strncmp(line, "panics:", 7) || !strncmp(line, "cost:", 5); }

/* the first sentence of the doc's prose: up to a period followed by a space or the end */
static void first_sentence(const char *doc, Buf *out) {
	bclear(out);
	for (const char *l = doc; *l;) {
		const char *e = strchr(l, '\n');
		if (!e) e = l + strlen(l);
		if (!is_tagged(l) && e > l) {
			if (out->n) badd(out, " ", 1);
			for (const char *p = l; p < e; p++) {
				badd(out, p, 1);
				if (*p != '.' || (p + 1 < e && p[1] != ' ')) continue;
				if (p > l && p[-1] == '.') continue;   /* ... */
				const char *w = p;
				while (w > l && w[-1] != ' ') w--;
				if ((p - w == 3 && (!memcmp(w, "e.g", 3) || !memcmp(w, "i.e", 3))) || (p - w == 2 && !memcmp(w, "vs", 2))) continue;
				return;
			}
		}
		l = *e ? e + 1 : e;
	}
}

/* the panics: line of a doc, or "" */
static const char *panics_line(const char *doc, Buf *out) {
	bclear(out);
	for (const char *l = doc; *l;) {
		const char *e = strchr(l, '\n');
		if (!e) e = l + strlen(l);
		if (!strncmp(l, "panics:", 7)) { badd(out, l, (size_t)(e - l)); break; }
		l = *e ? e + 1 : e;
	}
	return out->v;
}

/* the C function an extern binds: its #link name, else its own */
static StrId c_name(u32 n) { u32 link = extra.v[NA(n) + 3]; return link != NONE ? link : TOKSTR(NT(n)); }

/* ---- a module's declarations, doc and name ---- */
typedef struct { u32 node; u32 file; } Item;
typedef VEC(Item) Items;

/* the declarations of module unit to show, in file and source order */
static void module_items(u32 unit, Items *items) {
	items->n = 0;
	mod_types_n = 0;
	for (u32 f = unit; f < mods.n && mods.v[f].unit == unit; f++) {
		u32 root = mods.v[f].root;
		if (root == NONE) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if (NK(n) == N_STRUCT || NK(n) == N_ENUM) {
				if (mod_types_n == mod_types_cap) { mod_types_cap = mod_types_cap ? mod_types_cap * 2 : 256; mod_types = xrealloc(mod_types, mod_types_cap * sizeof *mod_types); }
				mod_types[mod_types_n++] = TOKSTR(NT(n));
			}
			if (!is_doc_decl(n) || (!show_all && !(NF(n) & F_PUB))) continue;
			Item it = {n, f};
			vpush(*items, it);
		}
	}
}

/* the module's doc: the comment block at the top of its first file, unless a declaration follows it */
static void module_doc(u32 unit, Buf *out) {
	bclear(out);
	const char *s = mods.v[unit].src;
	i64 e = 0;
	while (s[e] && is_comment_line(s, e)) { while (s[e] && s[e] != '\n') e++; if (s[e]) e++; }
	if (e && !is_decl_line(s, e)) doc_at(s, e, out);
}

/* the module's name as an import would write it: std/x, vendor/x, else its path */
static void module_label(const char *key, Buf *out) {
	bclear(out);
	static char sd[4096], vd[4096];
	if (!sd[0]) { snprintf(sd, sizeof sd, "%s", std_dir); norm_path(sd); snprintf(vd, sizeof vd, "%s", vendor_dir); norm_path(vd); }
	size_t sl = strlen(sd), vl = strlen(vd);
	if (!strncmp(key, sd, sl) && key[sl] == '/') { bstr(out, "std"); bstr(out, key + sl); }
	else if (!strncmp(key, vd, vl) && key[vl] == '/') { bstr(out, "vendor"); bstr(out, key + vl); }
	else bstr(out, !strncmp(key, "./", 2) ? key + 2 : key);
}

/* ---- printing: a whole module, or one name ---- */
/* two signatures that differ in one parameter's type only: the text before it (ending in ": "), after it
   (from the , or ) that follows), and the two types. The caller frees the four strings. */
static int one_type_apart(const char *a, const char *b, char **pre, char **suf, char **ta, char **tb) {
	size_t la = strlen(a), lb = strlen(b), p = 0, s = 0;
	while (p < la && p < lb && a[p] == b[p]) p++;
	while (s < la - p && s < lb - p && a[la - 1 - s] == b[lb - 1 - s]) s++;
	/* back to the start of the type, on to its end */
	while (p > 0 && !(p >= 2 && a[p - 1] == ' ' && a[p - 2] == ':')) p--;
	if (p == 0) return 0;
	size_t ea = la - s, eb = lb - s;
	while (ea < la && a[ea] != ',' && a[ea] != ')') ea++;
	while (eb < lb && b[eb] != ',' && b[eb] != ')') eb++;
	if (ea == la || eb == lb || ea <= p || eb <= p) return 0;
	if (strcmp(a + ea, b + eb)) return 0;
	for (size_t k = p; k < ea; k++) if (a[k] == ',' || a[k] == ':' || a[k] == '(') return 0;
	for (size_t k = p; k < eb; k++) if (b[k] == ',' || b[k] == ':' || b[k] == '(') return 0;
	*pre = xstrdup(a); (*pre)[p] = 0;
	*suf = xstrdup(a + ea);
	*ta = xstrdup(a + p); (*ta)[ea - p] = 0;
	*tb = xstrdup(b + p); (*tb)[eb - p] = 0;
	return 1;
}

/* an item as one line: its signature, the first sentence of its doc, its panics: line */
static void item_lines(u32 n, u32 file, Buf *sig, Buf *sum, Buf *pan) {
	static Buf doc;
	signature(n, sig);
	ctor_form(sig);
	doc_at(mods.v[file].src, line_of(NT(n)), &doc);
	first_sentence(doc.v, sum);
	panics_line(doc.v, pan);
	if (undocumented_panic(n, doc.v)) bstr(pan, "panics: undocumented");
}

/* the line under a signature: the summary, else what stands in for it */
static void print_summary(u32 n, const char *indent, const char *sum, const char *pan) {
	if (!sum[0] && NK(n) == N_EXTERN) printf("%s(C: %s)\n", indent, str_of(c_name(n)));
	else if (!sum[0]) printf("%s(no doc)%s%s\n", indent, pan[0] ? "   " : "", pan);
	else printf("%s%s%s%s\n", indent, sum, pan[0] ? "   " : "", pan);
}

static void print_module(u32 unit) {
	static Buf label, doc, sum, sig, pan;
	static Items items;
	module_label(mods.v[unit].key, &label);
	module_doc(unit, &doc);
	first_sentence(doc.v, &sum);
	/* "strings: text functions ..." at the top of std/strings says strings twice */
	const char *sp = sum.v, *base = str_of(mods.v[unit].name);
	size_t bl = strlen(base);
	if (!strncmp(sp, base, bl) && sp[bl] == ':' && sp[bl + 1] == ' ') sp += bl + 2;
	if (!sum.n) sp = "(no doc)";
	printf("%s: %s\n", label.v, sp);
	module_items(unit, &items);
	if (items.n) printf("\n");
	/* every item's lines first: overloads of one name with the same doc then print as one line */
	char **sigs_ = xcalloc((items.n + 1) * sizeof *sigs_), **sums = xcalloc((items.n + 1) * sizeof *sums), **pans = xcalloc((items.n + 1) * sizeof *pans);
	for (u32 i = 0; i < items.n; i++) {
		item_lines(items.v[i].node, items.v[i].file, &sig, &sum, &pan);
		sigs_[i] = xstrdup(sig.v); sums[i] = xstrdup(sum.v); pans[i] = xstrdup(pan.v);
	}
	static Buf merged;
	for (u32 i = 0; i < items.n;) {
		u32 n = items.v[i].node;
		u32 j = i;
		bclear(&merged);
		char *pre = NULL, *suf = NULL;
		while (j + 1 < items.n && sums[i][0] && !strcmp(sums[i], sums[j + 1]) && !strcmp(pans[i], pans[j + 1])
			&& TOKSTR(NT(items.v[j + 1].node)) == TOKSTR(NT(n))) {
			char *p2, *s2, *t1, *t2;
			if (!one_type_apart(sigs_[i], sigs_[j + 1], &p2, &s2, &t1, &t2)) break;
			if (pre && (strcmp(pre, p2) || strcmp(suf, s2))) { free(p2); free(s2); free(t1); free(t2); break; }
			if (!pre) { pre = p2; suf = s2; bstr(&merged, pre); bstr(&merged, t1); } else { free(p2); free(s2); }
			bstr(&merged, " | "); bstr(&merged, t2);
			free(t1); free(t2);
			j++;
		}
		if (j > i) { bstr(&merged, suf); printf("%s\n", merged.v); }
		else printf("%s\n", sigs_[i]);
		free(pre); free(suf);
		print_summary(n, "    ", sums[i], pans[i]);
		i = j + 1;
	}
	for (u32 i = 0; i < items.n; i++) { free(sigs_[i]); free(sums[i]); free(pans[i]); }
	free(sigs_); free(sums); free(pans);
}

/* what has been printed: nothing, something, or a module's header line, which its first section follows
   with no blank line */
enum { OUT_NONE, OUT_TEXT, OUT_HEADER };
static int out_state;

/* a module's name before its part of the output, when several modules answer; in: one that only uses the
   type, after the module that declares it */
static void print_header(u32 unit, const char *in) {
	static Buf label;
	module_label(mods.v[unit].key, &label);
	if (out_state != OUT_NONE) printf("\n");
	printf("%s%s:\n", in, label.v);
	out_state = OUT_HEADER;
}

/* Type.name: the function name, and in type the type's */
static const char *split_dotted(const char *name, Buf *type) {
	bclear(type);
	const char *dot = strchr(name, '.');
	if (!dot) return name;
	badd(type, name, (size_t)(dot - name));
	return dot + 1;
}

/* the type a #builtin constructor's signature makes: Box of Box[T].make(x: T) -> Box[T], after an optional #unsafe */
static int ctor_makes(const char *sig, const char *type) {
	if (!strncmp(sig, "#unsafe ", 8)) sig += 8;
	size_t n = strlen(type);
	return !strncmp(sig, type, n) && (sig[n] == '.' || sig[n] == '[');
}

/* one name in a module: its signature and whole doc, every declaration of that name (overloads too). Type.name
   finds a function declared on a type. When the name is a struct or enum, *is_type is set and its constructors
   fn Type(...) are left to the type's sections. header: print the module's name before the first. Returns how
   many it printed; *private_only says a name was there but not pub */
static u32 print_decls(u32 unit, const char *name, int header, int *is_type, int *private_only) {
	static Buf doc, sig, type;
	static Items items;
	int saved = show_all;
	show_all = 1;
	module_items(unit, &items);
	show_all = saved;
	const char *fn = split_dotted(name, &type);
	*is_type = 0;
	if (!type.n) for (u32 i = 0; i < items.n; i++) {
		u32 n = items.v[i].node;
		if ((NK(n) == N_STRUCT || NK(n) == N_ENUM) && (show_all || (NF(n) & F_PUB)) && !strcmp(str_of(TOKSTR(NT(n))), name)) *is_type = 1;
	}
	u32 found = 0;
	for (u32 i = 0; i < items.n; i++) {
		u32 n = items.v[i].node;
		if (strcmp(str_of(TOKSTR(NT(n))), fn)) continue;
		if (*is_type && NK(n) == N_FN) continue;
		signature(n, &sig);
		int made = ctor_form(&sig);
		if (type.n) {
			int owned = NK(n) == N_FN && NB(n) && !strcmp(str_of(TOKSTR(NB(n))), type.v);
			if (!owned && !(made && ctor_makes(sig.v, type.v))) continue;
		}
		if (!show_all && !(NF(n) & F_PUB)) { *private_only = 1; continue; }
		doc_at(mods.v[items.v[i].file].src, line_of(NT(n)), &doc);
		if (header && !found) print_header(unit, "");
		else if (out_state == OUT_TEXT) printf("\n");
		found++;
		out_state = OUT_TEXT;
		printf("%s\n", sig.v);
		if (!doc.n && NK(n) == N_EXTERN) printf("    (C: %s)\n", str_of(c_name(n)));
		else if (!doc.n) printf("    (no doc)\n");
		for (const char *l = doc.v; *l;) {
			const char *e = strchr(l, '\n');
			if (!e) e = l + strlen(l);
			printf("    %.*s\n", (int)(e - l), l);
			l = *e ? e + 1 : e;
		}
		if (undocumented_panic(n, doc.v)) printf("    panics: undocumented\n");
	}
	return found;
}

/* ---- a type's functions: the ones that make it, take it, or give it ---- */
/* a type the dot-call converts a value to: a String's functions include Str's, an Array's include Slice's */
static const struct { const char *type, *to, *module; } converts[] = {{"String", "Str", "std/str"}, {"Array", "Slice", "std/array"}};

typedef struct {
	const char *name;      /* the type */
	u32 home;              /* the module that declares it, where it is written bare; elsewhere it is home::Name.
	                          NONE for --takes: any module's type of that name */
	const char *module;    /* --takes mod::Type: only mod's; NULL for any */
	int conv;              /* its entry in converts, or -1 */
} Query;

/* the last segment of a module's key: what other modules write before :: */
static const char *module_base(u32 unit) {
	const char *k = mods.v[unit].key, *s = strrchr(k, '/');
	return s ? s + 1 : k;
}

/* the one type a type node names under *, *mut, own and ? (and in a result, its value): File of ?own os::File.
   qual is the module written before ::, NONE when bare */
static int named_type(u32 ty, int in_result, StrId *name, u32 *qual) {
	while (ty != NONE && (NK(ty) == N_TY_PTR || NK(ty) == N_TY_OPT || (in_result && NK(ty) == N_TY_RESULT))) ty = NA(ty);
	if (ty == NONE || NK(ty) != N_TY_NAME || extra.v[NB(ty)] != 1) return 0;
	*name = extra.v[NB(ty) + 1];
	*qual = NA(ty);
	return 1;
}

/* whether module unit has use base: its names are written bare there */
static int uses_module(u32 unit, const char *base) {
	for (u32 f = unit; f < mods.n && mods.v[f].unit == unit; f++) {
		u32 root = mods.v[f].root;
		if (root == NONE) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if (NK(n) != N_USE) continue;
			for (u32 k = 0; k < NB(n); k++) if (!strcmp(str_of(TOKSTR(extra.v[NA(n) + k])), base)) return 1;
		}
	}
	return 0;
}

/* the prelude's modules: their types are written bare everywhere */
static int is_prelude(u32 unit) {
	static const char *prelude[] = {"std/str", "std/array", "std/map", "std/string", "std/core", "std/mem", "std/op"};
	static Buf label;
	module_label(mods.v[unit].key, &label);
	for (size_t i = 0; i < sizeof prelude / sizeof *prelude; i++) if (!strcmp(label.v, prelude[i])) return 1;
	return 0;
}

/* whether type node ty, in module unit, names the type q asks about */
static int names_type(u32 ty, int in_result, u32 unit, const Query *q) {
	StrId name;
	u32 qual;
	if (!named_type(ty, in_result, &name, &qual) || strcmp(str_of(name), q->name)) return 0;
	if (q->home == NONE && !q->module) return 1;
	if (q->home == NONE) return qual != NONE ? !strcmp(str_of(qual), q->module) : !strcmp(module_base(unit), q->module) || uses_module(unit, q->module);
	if (unit == q->home) return qual == NONE;
	if (qual != NONE) return !strcmp(str_of(qual), module_base(q->home));
	/* bare elsewhere: a prelude type, or one a use brings, unless the module declares its own of that name.
	   The caller has run module_items on unit, so mod_types holds its types */
	return !is_mod_type(q->name, strlen(q->name)) && (is_prelude(q->home) || uses_module(unit, module_base(q->home)));
}

/* where a hook's target sits: the parameter its #decl's first type parameter is, or -1 for the result
   (json::from_json picks the type it decodes). The #decl is looked for in the modules loaded, then in
   std/<module>; one not found is taken to dispatch on the first parameter */
static int hook_target(u32 n) {
	u32 impl = extra.v[NA(n) + 5];
	const char *module = str_of(TOKSTR(impl)), *hook = str_of(TOKSTR(impl + 2));
	static struct { StrId module, hook; int at; } seen[64];
	static u32 nseen;
	for (u32 i = 0; i < nseen; i++) if (seen[i].module == TOKSTR(impl) && seen[i].hook == TOKSTR(impl + 2)) return seen[i].at;
	u32 decl = NONE;
	for (int pass = 0; pass < 2 && decl == NONE; pass++) {
		if (pass) {   /* not loaded: std's hooks live in std/core, std/op, std/json, std/iterator */
			char *path = xfmt("%s/%s", std_dir, module), *file = xfmt("%s.pmr", path);
			struct stat sb;
			if (!stat(file, &sb)) {
				int quiet = errors_quiet, collect = diag_collect;
				errors_quiet = 1; diag_collect = 1;
				u32 errs = n_errors;
				load_module(path, NULL, NONE, NONE);
				n_errors = errs;   /* a hook's module that does not parse only leaves the guess */
				errors_quiet = quiet; diag_collect = collect;
			}
			free(path); free(file);
		}
		for (u32 f = 0; f < mods.n && decl == NONE; f++) {
			if (mods.v[f].root == NONE || strcmp(module_base(mods.v[f].unit), module)) continue;
			u32 root = mods.v[f].root;
			for (u32 i = 0; i < NB(root); i++) {
				u32 d = extra.v[NA(root) + i];
				if (NK(d) == N_FN && NX(d) == FN_DECL && !strcmp(str_of(TOKSTR(NT(d))), hook)) { decl = d; break; }
			}
		}
	}
	int at = 0;
	if (decl != NONE && toks.v[NT(decl) + 1].kind == T_LBRACK) {
		StrId tparam = TOKSTR(NT(decl) + 2);
		u32 rec = NA(decl), ps = extra.v[rec], np = extra.v[rec + 1];
		at = -1;
		for (u32 i = 0; i < np && at < 0; i++) {
			StrId name;
			u32 qual;
			if (named_type(NA(extra.v[ps + i]), 0, &name, &qual) && qual == NONE && name == tparam) at = (int)i;
		}
	}
	if (nseen < 64) { seen[nseen].module = TOKSTR(impl); seen[nseen].hook = TOKSTR(impl + 2); seen[nseen++].at = at; }
	return at;
}

enum { SEC_CTOR, SEC_FIRST, SEC_CONV, SEC_HOOK, SEC_ALSO, SEC_RETURNS, SEC_N };

/* which section of q's listing function n of module unit goes in, or -1. takes: only the ones that take it */
static int section_of(u32 n, u32 unit, const Query *q, int takes) {
	if (NK(n) != N_FN && NK(n) != N_EXTERN) return -1;
	if (NK(n) == N_FN && NX(n) == FN_DECL) return -1;   /* a hook's declaration: its parameters are type parameters */
	u32 rec = NA(n), ps = extra.v[rec], np = extra.v[rec + 1], ret = extra.v[rec + 2];
	int at = -1;
	for (u32 i = 0; i < np && at < 0; i++) if (names_type(NA(extra.v[ps + i]), 0, unit, q)) at = (int)i;
	if (NK(n) == N_FN && NX(n) == FN_IMPL) {
		/* a hook is the type's only where the type is its target: write_json(x: bool, w: *mut Writer) is bool's */
		int target = hook_target(n);
		int is_target = target >= 0 ? (u32)target < np && names_type(NA(extra.v[ps + target]), 0, unit, q) : !takes && names_type(ret, 1, unit, q);
		return is_target ? SEC_HOOK : at >= 0 ? SEC_ALSO : -1;
	}
	if (!takes && unit == q->home && NK(n) == N_FN) {
		if (NB(n) && !strcmp(str_of(TOKSTR(NB(n))), q->name)) return SEC_CTOR;
		static Buf sig;
		signature(n, &sig);
		if (ctor_form(&sig) && ctor_makes(sig.v, q->name)) return SEC_CTOR;
	}
	/* Mat4.translation(offset: Vec3) is called on Mat4, not on a Vec3 */
	if (at == 0 && !(NK(n) == N_FN && NB(n))) return SEC_FIRST;
	if (at >= 0) return SEC_ALSO;
	if (q->conv >= 0 && np) {
		static Buf label;
		module_label(mods.v[unit].key, &label);
		Query to = {converts[q->conv].to, NONE, NULL, -1};
		if (!strcmp(label.v, converts[q->conv].module) && names_type(NA(extra.v[ps]), 0, unit, &to)) return SEC_CONV;
	}
	if (!takes && names_type(ret, 1, unit, q)) return SEC_RETURNS;
	return -1;
}

/* the functions of module unit that make, take or give q's type, a section each. header: the module's name
   first. Returns how many it printed */
static u32 print_sections(u32 unit, const Query *q, int takes, const char *header) {
	static Items items;
	static Buf sig, sum, pan;
	module_items(unit, &items);
	int *sec = xcalloc((items.n + 1) * sizeof *sec);
	u32 total = 0;
	for (u32 i = 0; i < items.n; i++) { sec[i] = section_of(items.v[i].node, unit, q, takes); total += sec[i] >= 0; }
	if (total && header) print_header(unit, header);
	for (int s = 0; s < SEC_N && total; s++) {
		int any = 0;
		for (u32 i = 0; i < items.n; i++) {
			if (sec[i] != s) continue;
			if (!any++) {
				if (out_state == OUT_TEXT) printf("\n");
				out_state = OUT_TEXT;
				switch (s) {
				case SEC_CTOR: printf("constructors:\n"); break;
				case SEC_FIRST: printf("functions (first parameter):\n"); break;
				case SEC_CONV: printf("functions on %s (%s %s converts to it at a dot-call):\n", converts[q->conv].to, strchr("AEIOU", q->name[0]) ? "an" : "a", q->name); break;
				case SEC_HOOK: printf("hooks:\n"); break;
				case SEC_ALSO: printf("also takes %s:\n", q->name); break;
				case SEC_RETURNS: printf("returns %s:\n", q->name); break;
				}
			}
			u32 n = items.v[i].node;
			item_lines(n, items.v[i].file, &sig, &sum, &pan);
			printf("    %s\n", sig.v);
			print_summary(n, "        ", sum.v, pan.v);
		}
	}
	free(sec);
	return total;
}

static Query type_query(const char *name, u32 home) {
	Query q = {name, home, NULL, -1};
	for (int i = 0; i < (int)(sizeof converts / sizeof *converts); i++) if (!strcmp(converts[i].type, name)) q.conv = i;
	return q;
}

/* ---- the command: which modules, the command line ---- */
/* the module prefix of a .pmr file: without .pmr, _test or the OS suffix; NULL for a test file */
static char *module_prefix(const char *path) {
	size_t n = strlen(path);
	if (!is_pmr_name(path)) return NULL;
	n -= 4;
	const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
	size_t bn = n - (size_t)(b - path), bl;
	if (is_test_stem(b, bn)) return NULL;
	if (os_suffix(b, bn, &bl)) n -= bn - bl;
	return xfmt("%.*s", (int)n, path);
}

/* every module prefix under dir, skipping build and the folders a project walk skips (testdata, .x, _x) */
static void walk(const char *dir, StrList *out) {
	DIR *d = opendir(dir);
	if (!d) return;
	int folder_module = is_folder_module(dir);
	if (folder_module) vpush(*out, xstrdup(dir));
	for (struct dirent *e; (e = readdir(d));) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "build")) continue;
		char *p = !strcmp(dir, ".") ? xstrdup(e->d_name) : xfmt("%s/%s", dir, e->d_name);
		struct stat sb;
		if (stat(p, &sb)) { free(p); continue; }
		if (S_ISDIR(sb.st_mode)) {
			if (!skip_walk_dir(e->d_name)) walk(p, out);
			free(p); continue;
		}
		if (folder_module) { free(p); continue; }
		char *m = module_prefix(p);
		free(p);
		if (m) vpush(*out, m);
	}
	closedir(d);
}

typedef VEC(u32) Units;

/* every module under dir, in path order; one that does not parse, or has no file for this OS, is skipped */
static void load_dir(const char *dir, Units *units) {
	StrList prefixes = {0};
	walk(dir, &prefixes);
	qsort(prefixes.v, prefixes.n, sizeof(char *), cmp_str);
	errors_quiet = 1; diag_collect = 1;
	for (u32 i = 0; i < prefixes.n; i++) {
		if (i && !strcmp(prefixes.v[i], prefixes.v[i - 1])) continue;
		u32 errs = n_errors, first = mods.n;
		u32 unit = load_module(prefixes.v[i], NULL, NONE, NONE);
		if (unit < first || n_errors != errs) continue;
		vpush(*units, unit);
	}
}

/* a std/ or vendor/ path is where an import would find it */
static char *resolve(const char *arg) {
	if (!strcmp(arg, "std")) return xstrdup(std_dir);
	if (!strcmp(arg, "vendor")) return xstrdup(vendor_dir);
	if (!strncmp(arg, "std/", 4)) return xfmt("%s/%s", std_dir, arg + 4);
	if (!strncmp(arg, "vendor/", 7)) return xfmt("%s/%s", vendor_dir, arg + 7);
	char *p = xstrdup(arg);
	size_t n = strlen(p);
	while (n > 1 && p[n - 1] == '/') p[--n] = 0;
	return p;
}

/* one name in the modules units: each module's declarations of it; for a type, its functions from every
   module. in_dir: several modules, each under its name */
static int show_name(Units *units, const char *name, int in_dir, const char *target) {
	u32 found = 0;
	int private_only = 0;
	for (u32 i = 0; i < units->n; i++) {
		u32 home = units->v[i];
		int is_type = 0;
		u32 shown = print_decls(home, name, in_dir, &is_type, &private_only);
		found += shown;
		if (!shown || !is_type) continue;
		Query q = type_query(name, home);
		print_sections(home, &q, 0, NULL);
		for (u32 j = 0; j < units->n; j++) if (j != i) print_sections(units->v[j], &q, 0, "in ");
		if (q.conv >= 0 && !in_dir) {
			static Buf label;
			module_label(mods.v[home].key, &label);
			if (strcmp(label.v, converts[q.conv].module))
				printf("\n%s converts to %s at a dot-call: pomar api %s %s lists those functions\n", name, converts[q.conv].to, converts[q.conv].module, converts[q.conv].to);
		}
	}
	if (found) return 0;
	if (in_dir) fprintf(stderr, "pomar: no module under %s has %s%s\n", target, name, private_only ? " (a private one: --all shows it)" : "");
	else {
		static Buf label;
		module_label(mods.v[units->v[0]].key, &label);
		if (private_only) fprintf(stderr, "pomar: %s is private to %s (--all shows it)\n", name, label.v);
		else fprintf(stderr, "pomar: %s has no %s\n", label.v, name);
	}
	return 1;
}

/* --takes Type: the functions whose parameters take a type of that name, from whichever module; --takes mod::Type
   only mod's */
static int show_takes(Units *units, const char *type, int in_dir, const char *target) {
	const char *colons = strstr(type, "::");
	char *module = colons ? xfmt("%.*s", (int)(colons - type), type) : NULL;
	Query q = {colons ? colons + 2 : type, NONE, module, -1};
	u32 found = 0;
	for (u32 i = 0; i < units->n; i++) found += print_sections(units->v[i], &q, 1, in_dir ? "" : NULL);
	free(module);
	if (found) return 0;
	fprintf(stderr, "pomar: no function in %s takes %s\n", target, type);
	return 1;
}

/* asked: --help, to stdout with success; else the command line was wrong */
static void api_usage(int asked) {
	fprintf(asked ? stdout : stderr, "usage: pomar api module|dir [name | --takes Type] [--all] [--os linux|android|macos|windows|wasm]\n");
	exit(asked ? 0 : 2);
}

int api_main(int argc, char **argv) {
	const char *target = NULL, *name = NULL, *takes = NULL;
	files_os = HOST_OS;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--all")) show_all = 1;
		else if (!strcmp(argv[i], "--os") && i + 1 < argc) files_os = argv[++i];
		else if (!strcmp(argv[i], "--takes") && i + 1 < argc) takes = argv[++i];
		else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) api_usage(1);
		else if (argv[i][0] == '-') api_usage(0);
		else if (!target) target = argv[i];
		else if (!name) name = argv[i];
		else api_usage(0);
	}
	if (!target || (name && takes)) api_usage(0);
	types_init();
	load_lenient = 1;
	char *path = resolve(target);
	Units units = {0};
	struct stat sb;
	int is_dir = !stat(path, &sb) && S_ISDIR(sb.st_mode) && !is_folder_module(path);
	/* vendor/raylib is the module raylib.pmr and a folder beside it: the module an import finds comes first */
	char *beside = xfmt("%s.pmr", path);
	int has_module = !is_dir || is_file(beside);
	free(beside);
	if (has_module) {
		char *prefix = module_prefix(path);
		if (!prefix) prefix = path;
		u32 unit = load_module(prefix, NULL, NONE, NONE);
		if (n_errors) return 1;
		vpush(units, unit);
	}
	if (is_dir) load_dir(path, &units);
	int in_dir = is_dir && !(has_module && units.n == 1);
	if (takes) return show_takes(&units, takes, in_dir, target);
	if (name) return show_name(&units, name, in_dir, target);
	for (u32 i = 0; i < units.n; i++) {
		if (i) printf("\n");
		print_module(units.v[i]);
	}
	return 0;
}
