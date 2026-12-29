/* pomar audit: every place a program leaves what the checker proves. The extern declarations, the libraries
 * and C or JS sources it links, the #unsafe and #alloc marks, and the calls into std that use C's malloc.
 * Parse only, no checking, and no file is read but the .pmr sources: the code audited need not be trusted.
 * A file that does not parse fails the command, as a module left out would be a boundary not listed. */
#include "load.h"
#include "auditcmd.h"
#include "os.h"

enum { CAT_EXTERN, CAT_FFI, CAT_UNSAFE, CAT_ALLOC, CAT_C_HEAP, CAT_N };
static const char *const cat_names[CAT_N] = {"extern", "ffi", "unsafe", "alloc", "c_heap"};

/* tok orders two findings of one line; NONE for a node with no token of its own */
typedef struct { int cat; const char *kind; u32 file, line, tok; char *detail; } Finding;
static VEC(Finding) findings;

/* ---- text buffers ---- */
typedef VEC(char) Buf;
static void badd(Buf *b, const char *s, size_t n) { vgrow(*b, (u32)n + 1); memcpy(b->v + b->n, s, n); b->n += (u32)n; b->v[b->n] = 0; }
static void bstr(Buf *b, const char *s) { badd(b, s, strlen(s)); }

/* ---- names: a file's path and its module, as the report shows them ---- */
static const char *shown_path(u32 file) {
	const char *p = mods.v[file].path;
	return !strncmp(p, "./", 2) ? p + 2 : p;
}

/* std/os, vendor/raylib, or the path the module loaded from */
static char *module_label(u32 unit) {
	static char sd[4096], vd[4096];
	if (!sd[0]) { snprintf(sd, sizeof sd, "%s", std_dir); norm_path(sd); snprintf(vd, sizeof vd, "%s", vendor_dir); norm_path(vd); }
	const char *key = mods.v[unit].key ? mods.v[unit].key : mods.v[unit].path;
	size_t sl = strlen(sd), vl = strlen(vd);
	if (!strncmp(key, sd, sl) && key[sl] == '/') return xfmt("std%s", key + sl);
	if (!strncmp(key, vd, vl) && key[vl] == '/') return xfmt("vendor%s", key + vl);
	return xstrdup(!strncmp(key, "./", 2) ? key + 2 : key);
}

static int is_std_unit(u32 unit, const char *module) {
	char *label = module_label(unit);
	int is = module ? !strncmp(label, "std/", 4) && !strcmp(label + 4, module) : !strncmp(label, "std/", 4);
	free(label);
	return is;
}

/* ---- findings ---- */
static void add(int cat, const char *kind, u32 file, u32 tok, char *detail) {
	Finding f = {cat, kind, file, 0, tok, detail};
	if (tok < toks.n) { u32 col; tok_pos(tok, &f.line, &col); }
	vpush(findings, f);
}

/* the source from token tok to the end of its line, as one short line: runs of white space are one space,
   a // comment and the { of a body are dropped, and it ends where the brackets around it close.
   prefix: a mark the token itself does not start at */
static char *excerpt(u32 tok, const char *prefix) {
	Buf b = {0};
	bstr(&b, prefix);
	if (tok >= toks.n) return b.v;
	const Module *m = &mods.v[toks.v[tok].mod];
	const char *s = m->src;
	u32 end = m->src_len;
	enum { LONGEST = 96 };
	int space = 0, depth = 0;
	/* no further than what is shown: a line may be megabytes long, and hold a mark every few bytes */
	for (u32 i = toks.v[tok].off; i < end && s[i] != '\n' && s[i] != '\r' && b.n <= LONGEST; i++) {
		char c = s[i];
		if (c == '/' && i + 1 < end && s[i + 1] == '/') break;
		/* the call around the marked expression is not part of it: f(#unsafe g(x), y) reads #unsafe g(x) */
		if (c == '(' || c == '[') depth++;
		else if ((c == ')' || c == ']') && depth-- == 0) break;
		else if (c == ',' && depth == 0) break;
		if (c == ' ' || c == '\t') { space = 1; continue; }
		if (space && b.n) badd(&b, " ", 1);
		space = 0;
		/* a string or a char literal goes out as written: its // is text */
		u32 e = i;
		if (c == '"' || (c == '\'' && i > 0 && s[i - 1] == 'c')) {
			u32 cap = i + (LONGEST + 4 > b.n ? LONGEST + 4 - b.n : 0);
			if (cap > end) cap = end;
			for (e = i + 1; e < cap && s[e] != c && s[e] != '\n'; e++) if (s[e] == '\\' && e + 1 < cap && s[e + 1] != '\n') e++;
			if (e >= end || s[e] == '\n') e = i;   /* not closed on its line: only the quote */
			else if (e == cap) e--;                /* literal runs past LONGEST: stop at the cap and truncate below */
		}
		badd(&b, s + i, e - i + 1);
		i = e;
	}
	if (b.n >= 2 && !strcmp(b.v + b.n - 2, " {")) b.v[b.n -= 2] = 0;
	if (b.n > LONGEST) {
		u32 cut = LONGEST;
		while (cut > 0 && ((u8)b.v[cut] & 0xc0) == 0x80) cut--;   /* not inside a UTF-8 sequence */
		b.n = cut; b.v[cut] = 0;
		bstr(&b, "...");
	}
	return b.v;
}

/* ---- the C heap: the calls doc/defaults.md lists, which use malloc and carry no #alloc ---- */
/* fn: NULL for the type's constructor, tls::Identity(...). native: only where std/fetch is not the browser's */
static const struct { const char *module, *type, *fn; int native; } heap_calls[] = {
	{"net", "Conn", "dial", 0}, {"net", "Listener", "listen", 0}, {"net", "Address", "resolve", 0},
	{"tls", "Roots", "system", 0}, {"tls", "Roots", "from_pem", 0}, {"tls", "Identity", NULL, 0},
	{"tls", "Conn", "connect", 0},
	{"http", "Response", "get", 0}, {"http", "Response", "post", 0}, {"http", "Response", "send", 0},
	{"fetch", "Request", "get", 1}, {"fetch", "Request", "post", 1}, {"fetch", "Request", "send", 1},
};

/* the top-level declarations of every file of module unit, one call each; stops at the first nonzero answer */
static int each_decl(u32 unit, int (*visit)(u32 n, const void *arg), const void *arg) {
	for (u32 f = unit; f < mods.n && mods.v[f].unit == unit; f++) {
		u32 root = mods.v[f].root;
		if (root >= nodes.n) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			int r = n < nodes.n ? visit(n, arg) : 0;
			if (r) return r;
		}
	}
	return 0;
}

/* an import that binds the qualifier: 1 when it is std/<module>, -1 when it is another module */
typedef struct { StrId qual; const char *module; } Bind;
static int import_binds(u32 n, const void *arg) {
	const Bind *b = arg;
	if (NK(n) != N_IMPORT) return 0;
	const char *path = str_of(NA(n)), *last = strrchr(path, '/');
	const char *bound = NB(n) != NONE ? str_of(NB(n)) : last ? last + 1 : path;
	if (strcmp(bound, str_of(b->qual))) return 0;
	return !strncmp(path, "std/", 4) && !strcmp(path + 4, b->module) ? 1 : -1;
}
static int binds(u32 unit, StrId qual, const char *module) {
	Bind b = {qual, module};
	return each_decl(unit, import_binds, &b) == 1;
}

static VecU32 work, local_uses, use_marks;

/* use net: the names of std/<module> are written bare */
typedef struct { u32 unit; const char *module; } Use;
static int use_brings(u32 n, const void *arg) {
	const Use *u = arg;
	if (NK(n) != N_USE) return 0;
	for (u32 k = 0; k < NB(n); k++) if (binds(u->unit, TOKSTR(extra.v[NA(n) + k]), u->module)) return 1;
	return 0;
}
static int local_use_brings(u32 unit, const char *module) {
	for (u32 i = 0; i < local_uses.n; i++) if (binds(unit, local_uses.v[i], module)) return 1;
	return 0;
}
static int declares_type(u32 n, const void *arg) {
	int k = NK(n);
	return (k == N_STRUCT || k == N_ENUM || k == N_ERROR || k == N_ERRSET) && TOKSTR(NT(n)) == *(const StrId *)arg;
}

/* whether a call on type name, written with qualifier qual (NONE: bare) in module unit, is on std/<module>'s type.
   A user's own module named net, or its own type Conn, is not std's */
static int names_std_type(u32 unit, u32 qual, StrId name, const char *module) {
	if (qual != NONE) return binds(unit, qual, module);
	if (is_std_unit(unit, module)) return 1;
	Use u = {unit, module};
	return (each_decl(unit, use_brings, &u) || local_use_brings(unit, module)) && !each_decl(unit, declares_type, &name);
}

/* n: an N_CALL or an N_DOTCALL */
static void heap_call(u32 n, u32 file) {
	u32 on = NA(n);
	if (on >= nodes.n || NK(on) != N_TYPEREF) return;
	if (NK(n) == N_CALL && NX(n) == CALL_FIELDS) return;   /* Type.with_fields(...) builds the struct, no function runs */
	u32 ty = NA(on);
	if (ty >= nodes.n || NK(ty) != N_TY_NAME || NB(ty) + 1 >= extra.n || extra.v[NB(ty)] != 1) return;
	const char *type = str_of(extra.v[NB(ty) + 1]), *fn = NK(n) == N_DOTCALL ? str_of(TOKSTR(NT(n))) : NULL;
	int wasm = !strcmp(files_os, "wasm");
	for (size_t i = 0; i < sizeof heap_calls / sizeof *heap_calls; i++) {
		if (strcmp(heap_calls[i].type, type) || (heap_calls[i].native && wasm)) continue;
		if (!fn != !heap_calls[i].fn || (fn && strcmp(fn, heap_calls[i].fn))) continue;
		if (!names_std_type(mods.v[file].unit, NA(ty), extra.v[NB(ty) + 1], heap_calls[i].module)) continue;
		add(CAT_C_HEAP, "c_heap_call", file, NT(on),
			fn ? xfmt("%s::%s.%s", heap_calls[i].module, type, fn) : xfmt("%s::%s", heap_calls[i].module, type));
		return;
	}
}

/* ---- the walk: every node under a file's declarations, from a work list, as an expression nests deeper
   than the C stack would hold ---- */
static void push(u32 n) { if (n < nodes.n) vpush(work, n); }
static u32 at(u32 i) { return i < extra.n ? extra.v[i] : NONE; }
static void push_list(u32 first, u32 count) { for (u32 i = 0; i < count && first + i < extra.n; i++) push(extra.v[first + i]); }

static const char *const lib_words[] = {"#library", "#framework", "#c_source", "#js_source"};
static const char *const lib_kinds[] = {"library", "framework", "c_source", "js_source"};

/* #library("SDL2", windows = "SDL2.lib", only = macos), from its record: the directive may span lines */
static char *library_detail(u32 n) {
	Buf b = {0};
	bstr(&b, lib_words[NX(n) & 3]);
	bstr(&b, "(\""); bstr(&b, str_of(NA(n))); bstr(&b, "\"");
	u32 rec = NB(n), pairs = at(rec);
	for (u32 i = 0; pairs != NONE && i < pairs && rec + 2 + 2 * i < extra.n; i++) {
		const char *key = str_of(extra.v[rec + 1 + 2 * i]), *value = str_of(extra.v[rec + 2 + 2 * i]);
		int bare = !strcmp(key, "only");   /* a platform's name, not a string */
		bstr(&b, ", "); bstr(&b, key); bstr(&b, bare ? " = " : " = \""); bstr(&b, value); bstr(&b, bare ? "" : "\"");
	}
	bstr(&b, ")");
	return b.v;
}

/* fn name, fn Type.name, or fn Type for a constructor */
static char *fn_detail(u32 n, const char *mark) {
	u32 owner = NB(n), name = NT(n);
	if (owner && owner != name && owner < toks.n) return xfmt("%s fn %s.%s", mark, str_of(TOKSTR(owner)), str_of(TOKSTR(name)));
	return xfmt("%s fn %s", mark, str_of(TOKSTR(name)));
}

static void visit(u32 n, u32 file) {
	u32 a = NA(n), b = NB(n);
	switch (NK(n)) {
	case N_LIST: case N_ARRAYLIT: case N_ANONLIT: push_list(a, b); return;
	case N_BLOCK:
		/* A use applies from its statement to the end of the block. Pop statements in source order, then NONE. */
		vpush(use_marks, local_uses.n);
		vpush(work, NONE);
		for (u32 i = b; i--; ) if (a + i < extra.n) push(extra.v[a + i]);
		return;
	case N_USE:
		if (use_marks.n) {
			for (u32 k = 0; k < b && a + k < extra.n; k++) vpush(local_uses, TOKSTR(extra.v[a + k]));
		}
		return;
	case N_FN:
		if (NF(n) & F_UNSAFEFN) add(CAT_UNSAFE, "unsafe_fn", file, NT(n), fn_detail(n, "#unsafe"));
		if (NF(n) & F_ALLOCFN) add(CAT_ALLOC, "alloc_fn", file, NT(n), fn_detail(n, "#alloc"));
		push_list(at(a), at(a + 1) == NONE ? 0 : at(a + 1));
		push(at(a + 3));
		return;
	case N_PARAM: push(b); return;   /* its default */
	case N_EXTERN: {
		const char *name = str_of(TOKSTR(NT(n)));
		u32 link = at(a + 3);
		add(CAT_EXTERN, "extern", file, NT(n), link != NONE ? xfmt("extern fn %s #link(\"%s\")", name, str_of(link)) : xfmt("extern fn %s", name));
		if (NF(n) & F_ALLOCFN) add(CAT_ALLOC, "alloc_extern", file, NT(n), xfmt("#alloc extern fn %s", name));
		return;
	}
	case N_LIBRARY: add(CAT_FFI, lib_kinds[NX(n) & 3], file, NT(n), library_detail(n)); return;
	case N_STATIC:
		if (NF(n) & F_UNSAFEFN) add(CAT_UNSAFE, "unsafe_global", file, NT(n), xfmt("#unsafe let mut %s", str_of(TOKSTR(NT(n)))));
		push(a);
		return;
	case N_SET:
		if (NF(n) & F_UNSAFEFN) add(CAT_UNSAFE, "unsafe_set", file, NT(n), excerpt(NT(n), "#unsafe "));
		push(a); push(b);
		return;
	case N_UNSAFE: add(CAT_UNSAFE, "unsafe_expr", file, NT(n), excerpt(NT(n), "")); push(a); return;
	case N_ALLOC: add(CAT_ALLOC, "alloc_call", file, NT(n), excerpt(NT(n), "")); push(a); return;
	/* #unsafe &mut g and #unsafe mut g.f(): the mark rides on the & or the mut, with no node of its own */
	case N_ADDR: case N_MARK:
		if (NF(n) & F_UNSAFEFN) add(CAT_UNSAFE, "unsafe_expr", file, NT(n), excerpt(NT(n), "#unsafe "));
		push(a);
		return;
	case N_LET: case N_UN: case N_DEREF: case N_NAMED: case N_RETURN: case N_EXPRSTMT: case N_FIELDX: case N_LOOP: case N_ARM:
		push(a); return;
	case N_INDEX: case N_BIN: push(a); push(b); return;
	case N_CAST: case N_IS: push(b); return;
	case N_CALL: case N_DOTCALL:
		heap_call(n, file);
		push(a);
		push_list(b + 1, at(b) == NONE ? 0 : at(b));
		return;
	case N_FIXEDLIT: push_list(b + 2, at(b + 1) == NONE ? 0 : at(b + 1)); return;
	case N_IF: push(a); push(at(b)); push(at(b + 1)); return;
	case N_IFLET: push_list(a, 3); push(at(a + 4)); return;   /* value, then, else; the guard after and */
	case N_IFAS: push(a); push_list(b + 1, 4); return;        /* then, else, guard, the let of if let k = x as V */
	case N_MATCH: {
		u32 arms = at(b + 1) == NONE ? 0 : at(b + 1);
		push(a);
		push_list(b + 2, arms);
		push(at(b + 2 + arms));   /* the let, as for N_IFAS */
		return;
	}
	case N_WHILE: push(a); push(at(b)); return;
	case N_FOR: { u32 vars = at(a) == NONE ? 0 : at(a); push(at(a + 1 + vars)); push(at(a + 2 + vars)); return; }
	case N_ORELSE: push(a); push(at(b + 2)); return;
	case N_BLOCKEXPR: { u32 params = at(a) == NONE ? 0 : at(a); push(at(a + 1 + params)); return; }
	default: return;
	}
}

static void audit_file(u32 file) {
	work.n = local_uses.n = use_marks.n = 0;
	push(mods.v[file].root);
	while (work.n) {
		u32 n = work.v[--work.n];
		if (n == NONE) local_uses.n = use_marks.v[--use_marks.n];
		else visit(n, file);
	}
}

/* by category, file, line, then place in the line: the same report whatever order the modules loaded in */
static int cmp_finding(const void *pa, const void *pb) {
	const Finding *a = pa, *b = pb;
	if (a->cat != b->cat) return a->cat < b->cat ? -1 : 1;
	int c = strcmp(shown_path(a->file), shown_path(b->file));
	if (c) return c;
	if (a->line != b->line) return a->line < b->line ? -1 : 1;
	if (a->tok != b->tok) return a->tok < b->tok ? -1 : 1;
	return strcmp(a->kind, b->kind);
}

/* ---- the report ---- */
/* one line of a terminal's text: a control byte in a path or a source line prints as ? */
static void put_plain(const char *s) {
	for (; *s; s++) putchar((u8)*s < 0x20 || *s == 0x7f ? '?' : *s);
}

/* the length of the UTF-8 sequence at s, 0 when the bytes are not one */
static int utf8_len(const u8 *s) {
	int n = s[0] < 0x80 ? 1 : (s[0] & 0xe0) == 0xc0 ? 2 : (s[0] & 0xf0) == 0xe0 ? 3 : (s[0] & 0xf8) == 0xf0 ? 4 : 0;
	for (int i = 1; i < n; i++) if ((s[i] & 0xc0) != 0x80) return 0;
	if (n == 2 && s[0] < 0xc2) return 0;                                         /* overlong */
	if (n == 3 && ((s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xed && s[1] > 0x9f))) return 0;   /* overlong, a surrogate */
	if (n == 4 && ((s[0] == 0xf0 && s[1] < 0x90) || s[0] > 0xf4 || (s[0] == 0xf4 && s[1] > 0x8f))) return 0;
	return n;
}

/* a JSON string: a path or a source line may hold any byte, and what is not UTF-8 goes out as U+FFFD */
static void put_json(const char *text) {
	putchar('"');
	for (const u8 *s = (const u8 *)text; *s;) {
		int n = utf8_len(s);
		if (!n) { fputs("\\ufffd", stdout); s++; continue; }
		if (n > 1) { fwrite(s, 1, (size_t)n, stdout); s += n; continue; }
		if (*s == '"' || *s == '\\') { putchar('\\'); putchar(*s); }
		else if (*s < 0x20 || *s == 0x7f) printf("\\u%04x", *s);
		else putchar(*s);
		s++;
	}
	putchar('"');
}

static void print_text(const u32 *counts) {
	for (int cat = 0, shown = 0; cat < CAT_N; cat++) {
		if (!counts[cat]) continue;
		if (shown++) printf("\n");
		printf("%s (%u)\n", cat_names[cat], counts[cat]);
		for (u32 i = 0; i < findings.n; i++) {
			const Finding *f = &findings.v[i];
			if (f->cat != cat) continue;
			char *label = module_label(mods.v[f->file].unit);
			printf("  "); put_plain(shown_path(f->file));
			printf(":%u  ", f->line); put_plain(f->detail);
			printf("  ["); put_plain(label); printf("]\n");
			free(label);
		}
	}
	if (!findings.n) { printf("0 findings\n"); return; }
	printf("\n%u finding%s:", findings.n, findings.n == 1 ? "" : "s");
	for (int cat = 0; cat < CAT_N; cat++) printf("%s %u %s", cat ? "," : "", counts[cat], cat_names[cat]);
	printf("\n");
}

static void print_json(const u32 *counts) {
	printf("{\n  \"summary\": {\"total\": %u", findings.n);
	for (int cat = 0; cat < CAT_N; cat++) printf(", \"%s\": %u", cat_names[cat], counts[cat]);
	printf("}");
	for (int cat = 0; cat < CAT_N; cat++) {
		printf(",\n  \"%s\": [", cat_names[cat]);
		int any = 0;
		for (u32 i = 0; i < findings.n; i++) {
			const Finding *f = &findings.v[i];
			if (f->cat != cat) continue;
			char *label = module_label(mods.v[f->file].unit);
			printf("%s\n    {\"file\": ", any++ ? "," : ""); put_json(shown_path(f->file));
			printf(", \"line\": %u, \"module\": ", f->line); put_json(label);
			printf(", \"kind\": \"%s\", \"detail\": ", f->kind); put_json(f->detail);
			printf("}");
			free(label);
		}
		printf(any ? "\n  ]" : "]");
	}
	printf("\n}\n");
}

/* ---- the command: which modules, the command line ---- */
/* Every module under dir with a file for this OS, as a prefix, in name order: what pomar check dir walks,
   the _test files too, as they are code of the project */
static void find_modules(const char *dir, StrList *out) {
	StrList names = {0};
	if (!dir_names(dir, &names)) return;
	for (u32 i = 0; i < names.n; i++) {
		char *path = !strcmp(dir, ".") ? xstrdup(names.v[i]) : xfmt("%s/%s", dir, names.v[i]);
		struct stat st;
		if (stat(path, &st) != 0) { free(path); continue; }
		if (S_ISDIR(st.st_mode)) {
			if (!skip_walk_dir(names.v[i])) find_modules(path, out);
		} else if (is_pmr_name(names.v[i])) {
			size_t stem = strlen(names.v[i]) - 4, base;
			if (is_test_stem(names.v[i], stem)) stem -= 5;
			const char *os = os_suffix(names.v[i], stem, &base);
			if (!os) base = stem;
			if (!os || os_matches(os)) {   /* x.pmr, x_linux.pmr and x_test.pmr all name x: load_module loads it once */
				path[strlen(path) - strlen(names.v[i]) + base] = 0;
				list_push(out, path);
			}
		}
		free(path);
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

/* the module the command line names; NONE for a plain folder. target_in_std: the command line named std or under it */
static u32 named = NONE;
static int target_in_std = 0;

/* The file with what it imports, or every module under the folder with what they import, and the prelude.
   An error is left in diags */
static void load(const char *target) {
	char *path = resolve(target);
	size_t sl = strlen(std_dir);
	target_in_std = sl && !strncmp(path, std_dir, sl) && (!path[sl] || path[sl] == '/');
	struct stat sb;
	int is_dir = !stat(path, &sb) && S_ISDIR(sb.st_mode) && !is_folder_module(path);
	/* vendor/raylib is the module raylib.pmr and a folder beside it: the module an import finds comes first */
	char *beside = xfmt("%s.pmr", path);
	int has_module = !is_dir || is_file(beside);
	free(beside);
	if (has_module) {
		if (is_pmr_name(path)) {
			if (!is_file(path)) load_fail("cannot read %s", path);
			else if (!load_root(path)) named = 0;
		} else {
			module_tests = MODULE_TESTS_RUN;
			named = load_module(path, NULL, NONE, NONE);
		}
	}
	if (is_dir && !n_errors) {
		StrList prefixes = {0};
		find_modules(path, &prefixes);
		if (!prefixes.n && !has_module) load_fail("no .pmr file in %s", path);
		module_tests = MODULE_TESTS_RUN;
		for (u32 i = 0; i < prefixes.n; i++) load_module(prefixes.v[i], NULL, NONE, NONE);
	}
	if (!n_errors) load_program(is_dir ? path : dir_of(path));
}

/* The load with its errors collected and the parser's style warnings dropped: an audit is not a check.
   A file of nothing but errors stops it at MAX_ERRORS. A function of its own: no local lives across the setjmp */
static void load_collecting(const char *target) {
	jmp_buf stop;
	diag_collect = 1;
	diag_bail = &stop;
	if (!setjmp(stop)) load(target);
	diag_bail = NULL;
	diag_collect = 0;
}

/* the errors of the load, with their notes; a warning and its notes are not shown */
static void print_errors(void) {
	int of_error = 0;
	for (u32 i = 0; i < diags.n; i++) {
		const Diag *d = &diags.v[i];
		if (d->kind != DIAG_NOTE) of_error = d->kind == DIAG_ERROR;
		if (!of_error) continue;
		if (d->file == NONE) { diag_flush(); fprintf(stderr, "pomar: %s\n", d->msg); }
		else diag_print(d);
	}
	diag_flush();
	if (n_errors > MAX_ERRORS) fprintf(stderr, "pomar: too many errors\n");
}

/* asked: --help, to stdout with success; else the command line was wrong */
static void audit_usage(int asked) {
	fprintf(asked ? stdout : stderr,
		"usage: pomar audit [file.pmr|dir] [--os linux|android|macos|windows|wasm] [--json] [--include-std]\n"
		"         the trust boundaries of a file and what it imports, or of every module under dir (default: .)\n"
		"         extern   extern fn declarations and their #link symbols\n"
		"         ffi      #library, #framework, #c_source, #js_source\n"
		"         unsafe   #unsafe fn, #unsafe let mut, #unsafe set, #unsafe expressions\n"
		"         alloc    #alloc fn, #alloc extern fn, #alloc calls\n"
		"         c_heap   calls into std that use C's malloc (doc/defaults.md): net/tls/http lookups, tls roots and identities, native fetch requests\n"
		"         --os name      the files of another OS\n"
		"         --json         one JSON object: summary, then an array per category\n"
		"         --include-std  the std modules too; vendor and project modules always list\n");
	exit(asked ? 0 : 2);
}

static int known_os(const char *os) {
	static const char *const names[] = {"linux", "android", "macos", "windows", "wasm"};
	for (size_t i = 0; i < sizeof names / sizeof *names; i++) if (!strcmp(os, names[i])) return 1;
	return 0;
}

int audit_main(int argc, char **argv) {
	const char *target = NULL;
	int json = 0, include_std = 0;
	files_os = HOST_OS;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) audit_usage(1);
		else if (!strcmp(argv[i], "--json")) json = 1;
		else if (!strcmp(argv[i], "--include-std")) include_std = 1;
		else if (!strcmp(argv[i], "--os") && i + 1 < argc && known_os(argv[i + 1])) files_os = argv[++i];
		else if (argv[i][0] == '-') audit_usage(0);
		else if (!target) target = argv[i];
		else audit_usage(0);
	}
	if (!target) target = ".";
	types_init();
	load_lenient = 1;              /* a module that cannot be read is an error here, not an exit inside the loader */
	load_tests = 1;                /* the _test files are code of the project */
	parse_no_embed = 1;            /* no #embed or #js_source file is opened */
	parse_lazy_std = !include_std; /* std's function bodies are only read when std is listed */

	load_collecting(target);
	print_errors();
	if (n_errors) return 1;

	u32 counts[CAT_N] = {0}, std_hidden = !include_std && target_in_std;
	for (u32 file = 0; file < mods.n; file++) {
		if (!include_std && is_std_unit(mods.v[file].unit, NULL)) { std_hidden |= mods.v[file].unit == named; continue; }
		audit_file(file);
	}
	if (findings.n) qsort(findings.v, findings.n, sizeof *findings.v, cmp_finding);
	/* a node the parser's sugar reads twice is one place in the source */
	u32 kept = 0;
	for (u32 i = 0; i < findings.n; i++) {
		const Finding *f = &findings.v[i], *prev = kept ? &findings.v[kept - 1] : NULL;
		if (prev && prev->cat == f->cat && prev->file == f->file && prev->tok == f->tok && !strcmp(prev->kind, f->kind)) continue;
		findings.v[kept++] = *f;
	}
	findings.n = kept;
	for (u32 i = 0; i < findings.n; i++) counts[findings.v[i].cat]++;
	if (json) print_json(counts); else print_text(counts);
	if (std_hidden) fprintf(stderr, "pomar: %s is a std module, which --include-std lists\n", target);
	return 0;
}
