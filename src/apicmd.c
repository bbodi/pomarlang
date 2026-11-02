/* pomar api: a module's surface, its pub declarations with their signatures and doc comments.
 * Parse only, no checking: a module with type errors still lists. */
#include "load.h"
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

static int show_all;   /* --all: private declarations too */

typedef VEC(char) Buf;
static void badd(Buf *b, const char *s, size_t n) { vgrow(*b, (u32)n + 1); memcpy(b->v + b->n, s, n); b->n += (u32)n; b->v[b->n] = 0; }
static void bstr(Buf *b, const char *s) { badd(b, s, strlen(s)); }
static void bclear(Buf *b) { b->n = 0; badd(b, "", 0); }

static int is_doc_decl(int k) { return k == N_FN || k == N_EXTERN || k == N_STRUCT || k == N_UNION || k == N_ERROR || k == N_ERRSET || k == N_STATIC; }

/* the start of the line before the line starting at ls; -1 at the top */
static i64 line_above(const char *s, i64 ls) {
	if (ls <= 0) return -1;
	i64 b = ls - 1;
	while (b > 0 && s[b - 1] != '\n') b--;
	return b;
}
static const char *skip_ws(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static int is_comment_line(const char *s, i64 b) { const char *p = skip_ws(s + b); return p[0] == '/' && p[1] == '/'; }
/* whether the line at b starts a declaration: fn, let, struct, union, error or extern */
static int is_decl_line(const char *s, i64 b) {
	const char *p = skip_ws(s + b);
	if (!strncmp(p, "pub ", 4)) p += 4;
	while (*p == '#') { while (*p && *p != ' ' && *p != '\n') p++; p = skip_ws(p); }
	if (!strncmp(p, "own ", 4)) p += 4;
	static const char *kw[] = {"fn ", "let ", "struct ", "union ", "error ", "extern "};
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
		if (sp && out->n && out->v[out->n - 1] != ' ') badd(out, " ", 1);
		sp = 0;
		badd(out, &c, 1);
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
	add_flat(out, m->src, b, e);
	int kind = NK(n);
	if (k >= m->tok_end || toks.v[k].kind != T_LBRACE || (kind != N_STRUCT && kind != N_UNION && kind != N_ERROR)) return;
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

/* the struct and union names declared in the module shown */
static StrId mod_types[256];
static u32 mod_types_n;
static int is_mod_type(const char *name, size_t n) {
	for (u32 i = 0; i < mod_types_n; i++) { const char *t = str_of(mod_types[i]); if (strlen(t) == n && !memcmp(t, name, n)) return 1; }
	return 0;
}

/* a #builtin constructor reads as it is called: with_cap[T](cap: int) -> Array(T) is Array(T).with_cap(cap: int) -> Array(T).
   One named with_cap, with_len, from_ptr or make, returning a type of this module that no parameter has */
static void ctor_form(Buf *sig) {
	const char *p = sig->v;
	int unsafe = 0;
	if (!strncmp(p, "pub ", 4)) p += 4;
	if (!strncmp(p, "#unsafe ", 8)) { p += 8; unsafe = 1; }
	if (strncmp(p, "#builtin fn ", 12)) return;
	p += 12;
	const char *name = p;
	while (*p && *p != '[' && *p != '(') p++;
	size_t nl = (size_t)(p - name);
	static const char *ctors[] = {"with_cap", "with_len", "from_ptr", "make"};
	int known = 0;
	for (int i = 0; i < 4; i++) if (strlen(ctors[i]) == nl && !memcmp(ctors[i], name, nl)) known = 1;
	if (!known) return;
	if (*p == '[') { while (*p && *p != ']') p++; if (*p) p++; }
	if (*p != '(') return;
	const char *params = p;
	int depth = 0;
	for (; *p; p++) { if (*p == '(' || *p == '[') depth++; else if (*p == ')' || *p == ']') { if (--depth == 0) break; } }
	if (*p != ')') return;
	const char *pend = p + 1;
	if (strncmp(pend, " -> ", 4)) return;
	const char *ret = pend + 4, *rh = ret;
	while (*rh && *rh != '(' && *rh != ' ') rh++;
	if (!is_mod_type(ret, (size_t)(rh - ret))) return;
	/* a parameter of the type itself: a function on a value, not a constructor */
	for (const char *q = params; q < pend; q++) {
		if (q > params && (q[-1] == ' ' || q[-1] == '*') && !strncmp(q, ret, (size_t)(rh - ret)) && !((q[rh - ret] >= 'a' && q[rh - ret] <= 'z') || (q[rh - ret] >= 'A' && q[rh - ret] <= 'Z'))) return;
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
}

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

typedef struct { u32 node; u32 file; } Item;
typedef VEC(Item) Items;
typedef VEC(char *) Paths;

/* the declarations of module unit to show, in file and source order */
static void module_items(u32 unit, Items *items) {
	items->n = 0;
	mod_types_n = 0;
	for (u32 f = unit; f < mods.n && mods.v[f].unit == unit; f++) {
		u32 root = mods.v[f].root;
		if (root == NONE) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if ((NK(n) == N_STRUCT || NK(n) == N_UNION) && mod_types_n < 256) mod_types[mod_types_n++] = TOKSTR(NT(n));
			if (!is_doc_decl(NK(n)) || (!show_all && !(NF(n) & F_PUB))) continue;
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
		u32 n = items.v[i].node;
		const char *src = mods.v[items.v[i].file].src;
		signature(n, &sig);
		ctor_form(&sig);
		doc_at(src, line_of(NT(n)), &doc);
		first_sentence(doc.v, &sum);
		panics_line(doc.v, &pan);
		if (undocumented_panic(n, doc.v)) bstr(&pan, "panics: undocumented");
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
		if (!sums[i][0] && NK(n) == N_EXTERN) printf("    (C: %s)\n", str_of(c_name(n)));
		else if (!sums[i][0]) printf("    (no doc)%s%s\n", pans[i][0] ? "   " : "", pans[i]);
		else printf("    %s%s%s\n", sums[i], pans[i][0] ? "   " : "", pans[i]);
		i = j + 1;
	}
	for (u32 i = 0; i < items.n; i++) { free(sigs_[i]); free(sums[i]); free(pans[i]); }
	free(sigs_); free(sums); free(pans);
}

/* one name: its signature and whole doc, every declaration of that name (op_ functions overload) */
static int print_name(u32 unit, const char *name) {
	static Buf label, doc, sig;
	static Items items;
	int saved = show_all, found = 0;
	show_all = 1;
	module_items(unit, &items);
	show_all = saved;
	module_label(mods.v[unit].key, &label);
	int private_only = 0;
	for (u32 i = 0; i < items.n; i++) {
		u32 n = items.v[i].node;
		if (strcmp(str_of(TOKSTR(NT(n))), name)) continue;
		if (!show_all && !(NF(n) & F_PUB)) { private_only = 1; continue; }
		signature(n, &sig);
		ctor_form(&sig);
		doc_at(mods.v[items.v[i].file].src, line_of(NT(n)), &doc);
		if (found++) printf("\n");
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
	if (found) return 0;
	if (private_only) fprintf(stderr, "pomar: %s is private to %s (--all shows it)\n", name, label.v);
	else fprintf(stderr, "pomar: %s has no %s\n", label.v, name);
	return 1;
}

/* the module prefix of a .pmr file: without .pmr, _test or the OS suffix; NULL for a test file */
static char *module_prefix(const char *path) {
	size_t n = strlen(path);
	if (n < 5 || strcmp(path + n - 4, ".pmr")) return NULL;
	n -= 4;
	const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
	size_t bn = n - (size_t)(b - path), bl;
	if (bn > 5 && !memcmp(b + bn - 5, "_test", 5)) return NULL;
	if (os_suffix(b, bn, &bl)) n -= bn - bl;
	return xfmt("%.*s", (int)n, path);
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* every module prefix under dir, skipping hidden folders and build */
static void walk(const char *dir, Paths *out) {
	DIR *d = opendir(dir);
	if (!d) return;
	for (struct dirent *e; (e = readdir(d));) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "build")) continue;
		char *p = !strcmp(dir, ".") ? xstrdup(e->d_name) : xfmt("%s/%s", dir, e->d_name);
		struct stat sb;
		if (stat(p, &sb)) { free(p); continue; }
		if (S_ISDIR(sb.st_mode)) { walk(p, out); free(p); continue; }
		char *m = module_prefix(p);
		free(p);
		if (m) vpush(*out, m);
	}
	closedir(d);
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

static void api_usage(void) {
	fprintf(stderr, "usage: pomar api module|dir [name] [--all] [--os linux|macos|windows|wasm]\n");
	exit(2);
}

int api_main(int argc, char **argv) {
	const char *target = NULL, *name = NULL;
	files_os = HOST_OS;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--all")) show_all = 1;
		else if (!strcmp(argv[i], "--os") && i + 1 < argc) files_os = argv[++i];
		else if (argv[i][0] == '-') api_usage();
		else if (!target) target = argv[i];
		else if (!name) name = argv[i];
		else api_usage();
	}
	if (!target) api_usage();
	types_init();
	load_lenient = 1;
	char *path = resolve(target);
	struct stat sb;
	if (!stat(path, &sb) && S_ISDIR(sb.st_mode)) {
		if (name) { fprintf(stderr, "pomar: a name goes with a module, not a folder: pomar api %s/module %s\n", target, name); return 2; }
		Paths prefixes = {0};
		walk(path, &prefixes);
		qsort(prefixes.v, prefixes.n, sizeof(char *), cmp_str);
		errors_quiet = 1; diag_collect = 1;   /* a module that does not parse, or has no file for this OS, is skipped */
		int shown = 0;
		for (u32 i = 0; i < prefixes.n; i++) {
			if (i && !strcmp(prefixes.v[i], prefixes.v[i - 1])) continue;
			u32 errs = n_errors, first = mods.n;
			u32 unit = load_module(prefixes.v[i], NULL, NONE, NONE);
			if (unit < first || n_errors != errs) continue;   /* no file for this OS, or it does not parse */
			if (shown++) printf("\n");
			print_module(unit);
		}
		return 0;
	}
	char *prefix = module_prefix(path);
	if (!prefix) prefix = path;
	u32 unit = load_module(prefix, NULL, NONE, NONE);
	if (n_errors) return 1;
	if (name) return print_name(unit, name);
	print_module(unit);
	return 0;
}
