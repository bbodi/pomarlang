/* pomar fmt: the one formatter, with no options.
 *
 * A file is lexed and parsed by the compiler's own front end first, so only code that parses is
 * touched. A second recursive descent over the same tokens then builds a document of text, line
 * breaks and groups (Wadler's pretty printer, as prettier has it), printed at WIDTH columns: a
 * group goes on one line when it fits, else every line break in it breaks. Comments ride on the
 * tokens they follow or precede. Alignment is a pass over the printed lines, on marker bytes the
 * document leaves in them. Before anything is written the result is lexed and parsed again: it
 * must parse, and its tokens and comments must be the input's. */
#include "ast.h"
#include <dirent.h>
#include <setjmp.h>
#include <sys/stat.h>

#define WIDTH 120
#define IND 4
#define CGAP 3          /* spaces between code and a trailing comment, at least */
#define AL '\x01'       /* align what follows with the same marker on the lines around */
#define CM '\x02'       /* a trailing comment starts here */

/* ---- the document ---- */

enum { D_TEXT, D_CAT, D_GROUP, D_INDENT, D_LINE, D_SOFT, D_HARD, D_IFBREAK, D_SUFFIX, D_BREAK, D_CHOICE };
/* TEXT: a = offset in pool, b = length. CAT: a = first kid, b = count. GROUP, INDENT, SUFFIX:
   a = the doc. IFBREAK: a = broken, b = flat (either NONE). LINE is a space when flat, SOFT
   nothing, HARD always breaks. SUFFIX waits for the end of the line (trailing comments). BREAK
   breaks the groups around it. CHOICE: a (a group) when it fits flat, else b when its first line
   fits, else a broken. hard: the doc holds a HARD or a BREAK, so its groups break. */
typedef struct { u8 kind, hard; u32 a, b; } Doc;
static VEC(Doc) docs;
static VEC(u32) kids, dstk;
static VEC(char) pool;

static u32 mkdoc(int kind, u32 a, u32 b, int hard) {
	Doc d = {(u8)kind, (u8)hard, a, b};
	vpush(docs, d);
	return docs.n - 1;
}
static int hard_of(u32 d) { return d != NONE && docs.v[d].hard; }
static u32 txtn(const char *s, u32 n) {
	vgrow(pool, n);
	memcpy(pool.v + pool.n, s, n);
	pool.n += n;
	return mkdoc(D_TEXT, pool.n - n, n, 0);
}
static u32 txt(const char *s) { return txtn(s, (u32)strlen(s)); }
static u32 sp(void) { return txt(" "); }
static u32 line(void) { return mkdoc(D_LINE, 0, 0, 0); }
static u32 soft(void) { return mkdoc(D_SOFT, 0, 0, 0); }
static u32 hard(void) { return mkdoc(D_HARD, 0, 0, 1); }
static u32 brk(void) { return mkdoc(D_BREAK, 0, 0, 1); }
static u32 group(u32 d) { return mkdoc(D_GROUP, d, 0, hard_of(d)); }
static u32 indent(u32 d) { return mkdoc(D_INDENT, d, 0, hard_of(d)); }
static u32 ifbreak(u32 a, u32 b) { return mkdoc(D_IFBREAK, a, b, 0); }
static u32 mark(void) { return ifbreak(txt("\x01"), NONE); }
static u32 catv(const u32 *xs, u32 n) {
	u32 st = kids.n, c = 0; int h = 0;
	for (u32 i = 0; i < n; i++) if (xs[i] != NONE) { vpush(kids, xs[i]); h |= hard_of(xs[i]); c++; }
	return mkdoc(D_CAT, st, c, h);
}
/* only for values already built: the order arguments are evaluated in is not defined */
#define CAT(...) catv((const u32[]){__VA_ARGS__}, (u32)(sizeof((const u32[]){__VA_ARGS__}) / sizeof(u32)))
/* docs pushed between beg and endc become one CAT, in order */
static u32 beg(void) { return dstk.n; }
static void put(u32 d) { if (d != NONE) vpush(dstk, d); }
static u32 endc(u32 m) {
	u32 n = dstk.n - m;
	u32 *xs = xrealloc(NULL, (n ? n : 1) * sizeof(u32));
	memcpy(xs, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	u32 r = catv(xs, n);
	free(xs);
	return r;
}

/* ---- tokens and their comments ---- */

static const char *S;   /* source of the file being formatted */
static u32 SN;
static u32 P;           /* current token */
static u32 base;        /* first token of the file */

typedef struct { u32 at, len; u8 blank; } Com;   /* text in cpool; blank: a blank line before it */
typedef struct {
	u32 lead, nlead;    /* comments on lines of their own before the token */
	u32 trail;          /* a comment after the token on its line, or NONE */
	u32 line;           /* source line of the token */
	u8 blank;           /* a blank line right before the token (after its leading comments) */
	u8 gap_blank;       /* a blank line before the token's first leading comment, or before it */
	u8 lead_used, trail_used;
} TokInfo;
static VEC(Com) coms;
static VEC(char) cpool;
static VEC(TokInfo) ti;

#define K(i) (toks.v[i].kind)
#define TI(i) (ti.v[(i) - base])
static int at(int k) { return K(P) == k; }
static int identc(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/* where token i's text ends in src */
static u32 tok_end(const char *s, u32 n, u32 i) {
	u32 o = toks.v[i].off, p;
	int k = K(i);
	switch (k) {
	case T_NL: case T_EOF: return o;
	case T_STR:
		if (o + 2 < n && s[o + 1] == '"' && s[o + 2] == '"') {
			p = o + 3;
			while (p + 2 < n && !(s[p] == '"' && s[p + 1] == '"' && s[p + 2] == '"')) p++;
			return p + 3 <= n ? p + 3 : n;
		}
		p = o + 1;
		while (p < n && s[p] != '"' && s[p] != '\n') p += s[p] == '\\' ? 2 : 1;
		return p + 1 <= n ? p + 1 : n;
	case T_STR_HEAD: case T_STR_MID: case T_STR_TAIL:   /* from " or } to the next ${ or the closing " */
		for (p = o + 1; p < n && s[p] != '"' && s[p] != '\n'; p += s[p] == '\\' ? 2 : 1) if (s[p] == '$' && p + 1 < n && s[p + 1] == '{') return p;
		return p + 1 <= n ? p + 1 : n;
	case T_CHAR:
		p = o + 2;
		if (p < n && s[p] == '\\') { p += 2; if (s[p - 1] == 'x') p += 2; } else p++;
		return p + 1 <= n ? p + 1 : n;
	case T_INT: case T_FLOAT:
		p = o;
		while (p < n) {
			char c = s[p];
			if (identc(c)) p++;
			else if (k == T_FLOAT && c == '.' && p + 1 < n && s[p + 1] >= '0' && s[p + 1] <= '9') p++;
			else if (k == T_FLOAT && (c == '+' || c == '-') && (s[p - 1] == 'e' || s[p - 1] == 'E')) p++;
			else break;
		}
		return p;
	}
	if (k == T_IDENT || k == T_TIDENT || k == T_DIRECTIVE || k >= T_KW_FIRST) {
		p = o + (k == T_DIRECTIVE);
		while (p < n && identc(s[p])) p++;
		return p;
	}
	return o + (u32)strlen(tok_name(k));
}

/* a comment's text: trailing blanks off, and one space after the // unless one is there */
static void put_comment(const char *c, u32 len) {
	while (len > 2 && (c[len - 1] == ' ' || c[len - 1] == '\t' || c[len - 1] == '\r')) len--;
	vpush(cpool, '/'); vpush(cpool, '/');
	if (len > 2 && c[2] != ' ' && c[2] != '/' && c[2] != '\t') vpush(cpool, ' ');
	for (u32 i = 2; i < len; i++) vpush(cpool, c[i]);
}

/* fills coms and ti for the tokens [first, end) of src */
static void scan_comments(const char *s, u32 n, u32 first, u32 end) {
	coms.n = 0; cpool.n = 0; ti.n = 0;
	base = first;
	for (u32 i = first; i < end; i++) { TokInfo t = {0, 0, NONE, 0, 0, 0, 0, 0}; vpush(ti, t); }
	u32 pos = 0, ln = 0, nl = 0, prev = NONE;
	for (u32 i = first; i < end; i++) {
		if (K(i) == T_NL) continue;
		u32 o = toks.v[i].off;
		TokInfo *t = &TI(i);
		t->lead = coms.n;
		int any_lead = 0;
		while (pos < o) {
			char c = s[pos];
			if (c == '\n') { ln++; nl++; pos++; continue; }
			if (c == '/' && pos + 1 < n && s[pos + 1] == '/') {
				u32 e = pos;
				while (e < n && s[e] != '\n') e++;
				Com cm = {cpool.n, 0, 0};
				put_comment(s + pos, e - pos);
				cm.len = cpool.n - cm.at;
				if (prev != NONE && nl == 0 && TI(prev).trail == NONE) {
					vpush(coms, cm);
					TI(prev).trail = coms.n - 1;
					t = &TI(i);
					t->lead = coms.n;
				} else {
					cm.blank = nl >= 2;
					if (!any_lead) t->gap_blank = nl >= 2;
					any_lead = 1;
					vpush(coms, cm);
					t = &TI(i);
					t->nlead++;
				}
				nl = 0;
				pos = e;
				continue;
			}
			pos++;
		}
		t->blank = nl >= 2;
		if (!any_lead) t->gap_blank = t->blank;
		t->line = ln;
		u32 e = tok_end(s, n, i);
		for (u32 p = o; p < e && p < n; p++) if (s[p] == '\n') ln++;
		pos = e > pos ? e : pos;
		prev = i;
		nl = 0;
	}
}

static jmp_buf fail_jmp;
static u32 fail_tok;
static void fail(void) { fail_tok = P; longjmp(fail_jmp, 1); }

/* comments on lines of their own before token i, each followed by a line break; with blanks,
   the blank lines between them and before the token are kept */
static u32 lead(u32 i, int blanks) {
	TokInfo *t = &TI(i);
	if (!t->nlead || t->lead_used) return NONE;
	t->lead_used = 1;
	u32 m = beg();
	for (u32 c = t->lead; c < t->lead + t->nlead; c++) {
		if (blanks && c > t->lead && coms.v[c].blank) put(hard());
		put(txtn(cpool.v + coms.v[c].at, coms.v[c].len));
		put(hard());
	}
	if (blanks && t->blank) put(hard());
	return endc(m);
}
/* the same comments before a closing bracket: each after a line break, inside the indentation */
static u32 lead_after(u32 i) {
	TokInfo *t = &TI(i);
	if (!t->nlead || t->lead_used) return NONE;
	t->lead_used = 1;
	u32 m = beg();
	for (u32 c = t->lead; c < t->lead + t->nlead; c++) {
		if (c > t->lead && coms.v[c].blank) put(hard());
		put(hard());
		put(txtn(cpool.v + coms.v[c].at, coms.v[c].len));
	}
	return endc(m);
}
/* the comment after token i on its line. It is printed at the end of the output line. When more
   of the same construct follows on that source line's continuation, the groups around break, so
   the comment stays next to its token. */
static u32 trail(u32 i) {
	TokInfo *t = &TI(i);
	if (t->trail == NONE || t->trail_used) return NONE;
	t->trail_used = 1;
	Com c = coms.v[t->trail];
	u32 d = mkdoc(D_SUFFIX, CAT(txt("\x02"), txtn(cpool.v + c.at, c.len)), 0, 0);
	int nk = K(i + 1);
	u32 q = i + 1;
	while (K(q) == T_NL) q++;
	int ends = (nk == T_NL || nk == T_SEMI || nk == T_EOF || nk == T_RBRACE) && K(q) != T_ELSE;
	return ends ? d : CAT(d, brk());
}
static u32 tok_text(u32 i) { u32 o = toks.v[i].off; return txtn(S + o, tok_end(S, SN, i) - o); }
static u32 eat(void) {
	if (at(T_EOF) || at(T_NL)) fail();
	u32 i = P++;
	u32 l = lead(i, 0), x = tok_text(i), t = trail(i);
	return CAT(l, x, t);
}
static u32 eatk(int k) { if (!at(k)) fail(); return eat(); }
/* a token the output spells its own way (separators): only its comments */
static u32 drop(void) {
	if (at(T_EOF)) fail();
	u32 i = P++;
	u32 l = lead(i, 0), t = trail(i);
	return CAT(l, t);
}
static void skipnl(void) { while (at(T_NL)) P++; }
/* newlines and ; after an item: the ; are dropped, their comments kept */
static void seps(void) { while (at(T_NL) || at(T_SEMI)) { if (at(T_SEMI)) put(drop()); else P++; } }
static u32 line_of(u32 i) { return TI(i).line; }
static const char *dname(void) { return str_of(TOKSTR(P)); }
/* any comment from token a's trailing one up to token b's leading ones */
static int comments_between(u32 a, u32 b) {
	if (TI(a).trail != NONE) return 1;
	for (u32 i = a + 1; i <= b; i++) {
		if (K(i) == T_NL) continue;
		if (TI(i).nlead || (i < b && TI(i).trail != NONE)) return 1;
	}
	return 0;
}

/* ---- lists ---- */

/* The items pushed since m, between open and the closing token close_k: on one line when they
   fit, else one item a line, indented, with a comma after every item. sep_flat: the comma only
   when flat (match arms). brace: a space inside the brackets when flat. force: always broken. */
static u32 list_doc(u32 open, u32 m, int close_k, int trailing, int brace, int force, int sep_flat) {
	u32 n = dstk.n - m;
	u32 *it = xrealloc(NULL, (n ? n : 1) * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	if (!at(close_k)) fail();
	u32 ci = P++;
	u32 la = lead_after(ci);
	u32 ct = tok_text(ci), ctr = trail(ci);
	u32 close = CAT(ct, ctr);
	if (!n && la == NONE) { free(it); return CAT(open, close); }
	u32 k = beg();
	put(brace ? line() : soft());
	for (u32 i = 0; i < n; i++) {
		put(it[i]);
		if (i + 1 < n) { put(sep_flat ? ifbreak(NONE, txt(",")) : txt(",")); put(line()); }
	}
	if (n && trailing && !sep_flat) put(ifbreak(txt(","), NONE));
	put(la);
	u32 inner = endc(k);
	free(it);
	u32 in = indent(inner), end = brace ? line() : soft(), f = force ? brk() : NONE;
	return group(CAT(open, in, end, close, f));
}

/* ---- types ---- */

static u32 f_type(void);
static u32 f_type_one(void);
static u32 f_expr(void);
static u32 f_unary(void);
static u32 f_stmt(void);
static u32 f_block(void);
static u32 f_if(int chain);
static u32 f_params(void);

static int is_numeric_kw(int k) { return k >= T_INT_T && k <= T_BOOL_T; }
/* these four follow parse.c, which decides with them what a bracket starts */
static int is_caps_tok(u32 p) {
	if (K(p) != T_IDENT) return 0;
	const char *s = str_of(TOKSTR(p)); int letter = 0;
	for (; *s; s++) { if (*s >= 'A' && *s <= 'Z') letter = 1; else if (!((*s >= '0' && *s <= '9') || *s == '_')) return 0; }
	return letter;
}
static u32 fixed_count_at(u32 p) {
	if ((K(p) == T_INT || is_caps_tok(p)) && K(p + 1) == T_RBRACK) return 1;
	if (K(p) == T_IDENT && K(p + 1) == T_COLONCOLON && is_caps_tok(p + 2) && K(p + 3) == T_RBRACK) return 3;
	return 0;
}
static int fixed_type_in_expr(void) {
	u32 c = at(T_LBRACK) ? fixed_count_at(P + 1) : 0;
	if (!c) return 0;
	u32 q = P + c + 2;
	int k = K(q);
	return is_numeric_kw(k) || k == T_TIDENT || k == T_LBRACK || k == T_STAR || k == T_QUESTION ||
		(k == T_IDENT && K(q + 1) == T_COLONCOLON);
}
static int type_args_then_call_at(u32 lp) {
	u32 q = lp + 1;
	int depth = 1, start = 1;
	for (; K(q) != T_EOF; q++) {
		int k = K(q);
		if (start) {
			start = 0;
			int tyk = is_numeric_kw(k) || k == T_TIDENT || k == T_STAR || k == T_QUESTION || k == T_LBRACK || k == T_OWN ||
				(k == T_IDENT && K(q + 1) == T_COLONCOLON);
			if (!tyk) return 0;
		}
		if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE) depth++;
		else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) { if (--depth == 0) break; }
		else if (k == T_COMMA && depth == 1) start = 1;
		else if (k == T_EQ) return 0;
	}
	return q > lp + 1 && K(q) == T_RPAREN && K(q + 1) == T_DOT && K(q + 2) == T_IDENT && K(q + 3) == T_LPAREN;
}
static int targs_ahead(void) {
	u32 q = P; int depth = 0;
	for (; K(q) != T_EOF; q++) {
		int k = K(q);
		if (k == T_LPAREN || k == T_LBRACK) depth++;
		else if (k == T_RPAREN || k == T_RBRACK) { if (--depth == 0) return k == T_RBRACK && K(q + 1) == T_LPAREN; }
	}
	return 0;
}
static int no_fill_args;

/* item, its comma dropped (the list prints its own); 0 when no comma followed */
static int comma_after(void) {
	if (!at(T_COMMA)) return 0;
	put(drop());
	return 1;
}

/* [ types ] or ( types ): type parameters and arguments. No trailing comma after ( types ):
   the parser tells Map(Str, int).with_cap from a struct literal by a type after each comma. */
static u32 f_type_list(int close_k) {
	u32 open = eat();
	u32 m = beg();
	while (!at(close_k)) {
		u32 k = beg();
		put(f_type());
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(open, m, close_k, close_k == T_RBRACK, 0, 0, 0);
}

static u32 f_type_name(int with_args) {
	u32 m = beg();
	put(eatk(T_TIDENT));
	while (at(T_DOT) && K(P + 1) == T_TIDENT) { put(eat()); put(eat()); }
	if (with_args && at(T_LPAREN) && !(no_fill_args && K(P + 1) == T_IDENT && K(P + 2) == T_EQ && !strcmp(str_of(TOKSTR(P + 1)), "fill")))
		put(f_type_list(T_RPAREN));
	return endc(m);
}

/* { [pub] name: type, ... }: struct and error fields, an anonymous struct, a variant's fields.
   Written over several lines it stays so; on one line it is joined when it fits. */
static u32 f_fields(void) {
	u32 ob = P;
	u32 open = eatk(T_LBRACE);
	skipnl();
	int force = !at(T_RBRACE) && line_of(P) != line_of(ob);
	u32 m = beg();
	int first = 1;
	while (!at(T_RBRACE)) {
		u32 k = beg();
		if (!first && TI(P).gap_blank) put(hard());
		if (at(T_PUB)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		put(eatk(T_COLON));
		put(mark());
		put(sp());
		put(f_type());
		comma_after();
		seps();
		put(endc(k));
		first = 0;
	}
	return list_doc(open, m, T_RBRACE, 1, 1, force, 0);
}

static u32 f_type(void) {
	u32 ok = f_type_one();
	if (!at(T_OR)) return ok;
	u32 m = beg();
	put(ok);
	while (at(T_OR)) { put(sp()); put(eat()); put(sp()); put(f_type_one()); }
	return endc(m);
}

static u32 f_fn_params(void);
static u32 f_type_one(void) {
	u32 m = beg();
	if (at(T_OWN)) { put(eat()); put(sp()); }
	if (at(T_DOTDOT) && K(P + 1) == T_DOT) { put(eat()); put(eat()); return endc(m); }
	if (at(T_DIRECTIVE) && !strcmp(dname(), "#any")) { put(eat()); return endc(m); }
	if (is_numeric_kw(K(P))) { put(eat()); return endc(m); }
	if (at(T_STAR)) {
		put(eat());
		if (at(T_MUT)) { put(eat()); put(sp()); }
		/* *[T] and *mut [T], the slice sugar; *[N]T falls through to the fixed array below */
		if (at(T_LBRACK) && !fixed_count_at(P + 1)) { put(eat()); put(f_type()); put(eatk(T_RBRACK)); return endc(m); }
		if (at(T_FN)) {
			/* *fn([own] [name:] type, ...) [-> type] */
			put(eat());
			put(f_fn_params());
			if (at(T_ARROW)) { put(sp()); put(eat()); put(sp()); put(f_type()); }
			return endc(m);
		}
		put(f_type_one());
		return endc(m);
	}
	if (at(T_QUESTION)) { put(eat()); put(f_type_one()); return endc(m); }
	if (at(T_LBRACK) && fixed_count_at(P + 1)) {
		u32 c = fixed_count_at(P + 1);
		put(eat());
		for (u32 i = 0; i < c; i++) put(eat());
		put(eatk(T_RBRACK));
		put(f_type_one());
		return endc(m);
	}
	if (at(T_STRUCT)) { put(eat()); put(sp()); put(f_fields()); return endc(m); }
	if (at(T_DIRECTIVE) && !strcmp(dname(), "#block")) {
		put(eat());
		put(f_params());
		if (at(T_ARROW)) { put(sp()); put(eat()); put(sp()); put(f_type()); }
		return endc(m);
	}
	if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { put(eat()); put(eat()); put(f_type_name(1)); return endc(m); }
	if (at(T_TIDENT)) { put(f_type_name(1)); return endc(m); }
	fail();
	return NONE;
}

/* the parameters of a *fn type: ( [own|mut] [name:] type, ... ) */
static u32 f_fn_params(void) {
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (at(T_OWN) || at(T_MUT)) { put(eat()); put(sp()); }
		if (at(T_IDENT) && K(P + 1) == T_COLON) { put(eat()); put(eat()); put(sp()); }
		put(f_type());
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(open, m, T_RPAREN, 1, 0, 0, 0);
}

/* ( [own|mut] name: type [= default], ... ) */
static u32 f_params(void) {
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (at(T_OWN) || at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		put(eatk(T_COLON));
		put(sp());
		put(f_type());
		if (at(T_EQ)) { put(sp()); put(eat()); put(sp()); put(f_expr()); }
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(open, m, T_RPAREN, 1, 0, 0, 0);
}

/* ---- expressions ---- */

static int binop(int k) {
	switch (k) {
	case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT: case T_EQEQ: case T_NE:
	case T_LT: case T_LE: case T_GT: case T_GE: case T_AND: case T_OR: case T_AMP: case T_PIPE:
	case T_CARET: case T_SHL: case T_SHR: case T_DOTDOT: case T_DOTDOTEQ:
		return 1;
	}
	return 0;
}

/* the token after the last literal that can hug a call's parentheses: a call with named
   arguments, an array, a block */
static u32 hug_end = NONE;

/* call arguments, [name =] expr. A last argument that is a literal hugs the parentheses when
   the call does not fit on its line: f(a, T(\n x = 1,\n)) instead of one argument a line. A
   multi-line block always does. */
static u32 f_args(void) {
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	int named = 0, huggable = 0;
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (at(T_IDENT) && K(P + 1) == T_EQ) { put(eat()); put(mark()); put(sp()); put(eat()); put(sp()); named = 1; }
		put(f_expr());
		huggable = hug_end == P;
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	u32 n = dstk.n - m;
	int hard_last = n > 0 && hard_of(dstk.v[dstk.n - 1]);
	int hug = (hard_last || huggable) && n > 0 && !TI(P).nlead && TI(P).trail == NONE;
	for (u32 i = m; hug && i + 1 < dstk.n; i++) if (hard_of(dstk.v[i])) hug = 0;
	if (!hug) {
		u32 r = list_doc(open, m, T_RPAREN, 1, 0, 0, 0);
		if (named) hug_end = P;
		return r;
	}
	/* both layouts share the item docs; only one is printed */
	u32 *it = xrealloc(NULL, n * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	u32 cp = P;
	u32 normal = list_doc(open, m, T_RPAREN, 1, 0, 0, 0);
	u32 k = beg();
	for (u32 i = 0; i + 1 < n; i++) { put(it[i]); put(txt(", ")); }
	u32 head = group(endc(k));
	u32 hugged = CAT(open, head, it[n - 1], tok_text(cp));
	free(it);
	if (named) hug_end = P;
	if (hard_last) return hugged;
	return mkdoc(D_CHOICE, normal, hugged, 0);
}

/* [ items ]. Written as rows of several items, the rows stay, and columns of single literals
   line up (numbers to the right). Otherwise like any list. */
static u32 f_array_items(u32 open) {
	u32 m = beg();
	VEC(u32) ft = {0};      /* first token of each item */
	VEC(u32) nt = {0};      /* its token count, comma included */
	while (!at(T_RBRACK)) {
		u32 k = beg();
		u32 f = P;
		vpush(ft, f);
		put(f_expr());
		int c = comma_after();
		vpush(nt, P - f);
		put(endc(k));
		if (!c) break;
	}
	u32 n = dstk.n - m;
	u32 rows = 0, maxrow = 0, run = 0;
	for (u32 i = 0; i < n; i++) {
		if (i == 0 || line_of(ft.v[i]) != line_of(ft.v[i - 1])) { rows++; run = 0; }
		if (++run > maxrow) maxrow = run;
	}
	if (rows < 2 || maxrow < 2) {
		free(ft.v); free(nt.v);
		u32 r = list_doc(open, m, T_RBRACK, 1, 0, 0, 0);
		hug_end = P;
		return r;
	}
	/* a table: single literals (or a negated one), no comments in them, line up in columns */
	int simple = 1;
	u32 *w = xcalloc(n * sizeof(u32));
	int *num = xcalloc(n * sizeof(int));
	for (u32 i = 0; i < n && simple; i++) {
		u32 f = ft.v[i], c = nt.v[i], toklen = c - (K(f + c - 1) == T_COMMA);
		int lit = K(f + toklen - 1);
		if (!(toklen == 1 || (toklen == 2 && K(f) == T_MINUS))) simple = 0;
		if (lit != T_INT && lit != T_FLOAT && lit != T_CHAR && lit != T_STR && lit != T_IDENT && lit != T_TRUE && lit != T_FALSE) simple = 0;
		for (u32 t = f; t < f + c; t++) if (TI(t).nlead) simple = 0;
		if (!simple) break;
		for (u32 t = f; t < f + toklen; t++) {
			u32 o = toks.v[t].off, e = tok_end(S, SN, t);
			for (u32 p = o; p < e; p++) if (((u8)S[p] & 0xc0) != 0x80) w[i]++;
		}
		num[i] = lit == T_INT || lit == T_FLOAT;
	}
	u32 colw[4096] = {0};
	if (simple) {
		u32 col = 0;
		for (u32 i = 0; i < n; i++) {
			if (i > 0 && line_of(ft.v[i]) != line_of(ft.v[i - 1])) col = 0;
			if (col < 4096 && w[i] > colw[col]) colw[col] = w[i];
			col++;
		}
	}
	u32 *it = xrealloc(NULL, n * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	u32 k = beg();
	u32 col = 0;
	char pad[4200];
	memset(pad, ' ', sizeof pad);
	for (u32 i = 0; i < n; i++) {
		int newrow = i == 0 || line_of(ft.v[i]) != line_of(ft.v[i - 1]);
		if (newrow) { put(hard()); col = 0; }
		u32 cw = simple && col < 4096 ? colw[col] : 0;
		if (simple && num[i] && cw > w[i]) put(txtn(pad, cw - w[i]));
		put(it[i]);
		put(txt(","));
		int lastinrow = i + 1 == n || line_of(ft.v[i + 1]) != line_of(ft.v[i]);
		if (!lastinrow) {
			if (simple && !num[i] && cw > w[i]) put(txtn(pad, cw - w[i]));
			put(sp());
		}
		col++;
	}
	if (!at(T_RBRACK)) fail();
	u32 ci = P++;
	put(lead_after(ci));
	u32 inner = endc(k);
	u32 ct = tok_text(ci), ctr = trail(ci);
	free(ft.v); free(nt.v); free(w); free(num); free(it);
	u32 in = indent(inner), h = hard();
	hug_end = P;
	return CAT(open, in, h, ct, ctr);
}

/* { [params =>] statements }, as a block argument */
static u32 f_block_rest(u32 ob, u32 open, u32 head);
static u32 f_block_expr(void) {
	u32 ob = P;
	u32 open = eat();
	u32 q = P;
	while (K(q) == T_NL) q++;
	u32 r = q;
	while (K(r) == T_IDENT || K(r) == T_OWN || K(r) == T_MUT) {
		if (K(r) == T_OWN || K(r) == T_MUT) r++;
		r++;
		if (K(r) == T_COMMA) r++; else break;
	}
	int has = K(r) == T_FATARROW && r != q;
	u32 head = NONE;
	if (K(q) == T_FATARROW) { P = q; head = eat(); }
	else if (has) {
		P = q;
		u32 m = beg();
		while (!at(T_FATARROW)) {
			if (at(T_OWN)) { put(eat()); put(sp()); }
			if (at(T_MUT)) { put(eat()); put(sp()); }
			put(eatk(T_IDENT));
			if (at(T_COMMA)) { put(eat()); put(sp()); } else break;
		}
		put(sp());
		put(eatk(T_FATARROW));
		head = endc(m);
	}
	u32 body = f_block_rest(ob, open, head);
	hug_end = P;
	return body;
}

static u32 f_primary(void) {
	u32 m = beg();
	switch (K(P)) {
	case T_INT: case T_FLOAT: case T_CHAR: case T_STR: case T_TRUE: case T_FALSE:
		return eat();
	case T_STR_HEAD: {
		/* "a ${x} b": the whole literal verbatim, through the tail piece that closes it */
		u32 i = P, j = P, depth = 0;
		for (;; j++) {
			int k = K(j);
			if (k == T_STR_HEAD) depth++;
			else if (k == T_STR_TAIL && --depth == 0) break;
			else if (k == T_EOF) fail();
		}
		u32 l = lead(i, 0), t = trail(j);
		u32 o = toks.v[i].off, e = tok_end(S, SN, j);
		P = j + 1;
		return CAT(l, txtn(S + o, e - o), t);
	}
	case T_IDENT:
		put(eat());
		if (at(T_COLONCOLON)) {
			put(eat());
			if (at(T_TIDENT)) {
				int wa = K(P + 1) == T_LPAREN && type_args_then_call_at(P + 1);
				put(f_type_name(wa));
			} else put(eatk(T_IDENT));
		}
		return endc(m);
	case T_TIDENT: {
		int wa = K(P + 1) == T_LPAREN && type_args_then_call_at(P + 1);
		return f_type_name(wa);
	}
	case T_LPAREN:
		put(eat()); put(f_expr()); put(eatk(T_RPAREN));
		return endc(m);
	case T_LBRACK:
		if (fixed_type_in_expr()) {
			int save = no_fill_args;
			no_fill_args = 1;
			put(f_type_one());
			no_fill_args = save;
			if (at(T_LPAREN)) {
				put(eat());
				if (at(T_IDENT) && K(P + 1) == T_EQ) { put(eat()); put(sp()); put(eat()); put(sp()); }
				put(f_expr());
				put(eatk(T_RPAREN));
			} else if (at(T_LBRACK)) {
				u32 o = eat();
				put(f_array_items(o));
			} else fail();
			return endc(m);
		}
		{ u32 o = eat(); return f_array_items(o); }
	case T_LBRACE: return f_block_expr();
	case T_IF: return f_if(0);
	case T_ARENA: put(eat()); put(sp()); put(f_block()); return endc(m);
	case T_STRUCT:
		put(eat()); put(f_args());
		return endc(m);
	case T_DIRECTIVE: {
		const char *d = dname();
		if (!strcmp(d, "#cast") || !strcmp(d, "#bitcast")) {
			put(eat()); put(eatk(T_LPAREN)); put(f_type()); put(eatk(T_COMMA)); put(sp()); put(f_expr()); put(eatk(T_RPAREN));
			return endc(m);
		}
		if (!strcmp(d, "#sizeof")) { put(eat()); put(eatk(T_LPAREN)); put(f_type()); put(eatk(T_RPAREN)); return endc(m); }
		if (!strcmp(d, "#embed") || !strcmp(d, "#build")) { put(eat()); put(eatk(T_LPAREN)); put(eatk(T_STR)); put(eatk(T_RPAREN)); return endc(m); }
		if (!strcmp(d, "#here")) return eat();
		if (!strcmp(d, "#unsafe")) { put(eat()); put(sp()); put(f_unary()); return endc(m); }
		fail();
	}
	}
	if (is_numeric_kw(K(P)) && K(P + 1) == T_LPAREN) {
		put(eat()); put(eat()); put(f_expr()); put(eatk(T_RPAREN));
		return endc(m);
	}
	fail();
	return NONE;
}

static u32 f_postfix(void) {
	u32 m = beg();
	put(f_primary());
	for (;;) {
		if (at(T_DOT) && K(P + 1) == T_IDENT) {
			int own_line = line_of(P) != line_of(P - 1);   /* a chain written one call a line keeps its lines */
			u32 m2 = beg();
			put(eat()); put(eat());
			if (at(T_LBRACK) && targs_ahead()) put(f_type_list(T_RBRACK));
			if (at(T_LPAREN)) put(f_args());
			u32 seg = endc(m2);
			put(own_line ? indent(CAT(hard(), seg)) : seg);
		} else if (at(T_LBRACK) && targs_ahead()) {
			put(f_type_list(T_RBRACK));
			put(f_args());
		} else if (at(T_LBRACK)) {
			put(eat()); put(f_expr()); put(eatk(T_RBRACK));
		} else if (at(T_LPAREN)) {
			put(f_args());
		} else break;
	}
	return endc(m);
}

static u32 f_unary(void) {
	u32 m = beg();
	switch (K(P)) {
	case T_MINUS: case T_TILDE: case T_STAR:
		put(eat()); put(f_unary()); return endc(m);
	case T_NOT: case T_OWN: case T_MUT:
		put(eat()); put(sp()); put(f_unary()); return endc(m);
	case T_AMP:
		put(eat());
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(f_unary());
		return endc(m);
	case T_IN:   /* in(dest) e */
		put(eat()); put(eatk(T_LPAREN)); put(f_expr()); put(eatk(T_RPAREN)); put(sp());
		put(f_expr());
		return endc(m);
	}
	return f_postfix();
}

/* a chain of one operator breaks after the operator, the rest indented; orelse never breaks */
static u32 f_expr(void) {
	u32 first = f_unary();
	u32 m = beg();
	int bin = 0;
	for (;;) {
		if (at(T_ORELSE)) {
			put(sp()); put(eat()); put(sp());
			if (at(T_IDENT) && K(P + 1) == T_LBRACE) { put(eat()); put(sp()); put(f_block()); }
			else if (at(T_LBRACE)) put(f_block());
			else if (at(T_RETURN) || at(T_BREAK) || at(T_CONTINUE)) put(f_stmt());
			else put(f_unary());
			continue;
		}
		if (!binop(K(P)) || (at(T_EQEQ) && K(P + 1) == T_LBRACE)) break;   /* if x == { cases }: f_if takes the == */
		if (at(T_DOTDOT) || at(T_DOTDOTEQ)) { put(eat()); put(f_unary()); continue; }
		bin = 1;
		put(sp()); put(eat()); put(line()); put(f_unary());
	}
	u32 rest = endc(m);
	if (!bin) return CAT(first, rest);
	u32 in = indent(rest);
	return group(CAT(first, in));
}

/* ---- statements ---- */

/* The statements of a block whose { is token ob, already printed as open. One statement written
   on one line with its braces stays on one line when it fits; everything else is a statement a line. */
static int expand_block;   /* the next block is part of an if with an else: never on one line */
static u32 f_block_rest(u32 ob, u32 open, u32 head) {
	int expand = expand_block;
	expand_block = 0;
	u32 m = beg();
	u32 n = 0;
	u32 hd = head == NONE ? NONE : CAT(sp(), head);
	skipnl();
	seps();
	u32 pre = dstk.n > m ? endc(m) : NONE;   /* comments of ; right after the { */
	m = beg();
	put(pre);
	while (!at(T_RBRACE)) {
		if (at(T_EOF)) fail();
		u32 k = beg();
		if (n > 0) { put(hard()); if (TI(P).gap_blank) put(hard()); }
		put(lead(P, 1));
		put(f_stmt());
		seps();
		put(endc(k));
		n++;
	}
	u32 cb = P;
	int oneline = !expand && n == 1 && line_of(ob) == line_of(cb) && !comments_between(ob, cb);
	u32 la = lead_after(cb);
	P++;
	u32 ct = tok_text(cb), ctr = trail(cb);
	u32 close = CAT(ct, ctr);
	u32 body = endc(m);
	if (n == 0 && la == NONE) return head == NONE ? CAT(open, body, close) : CAT(open, hd, sp(), body, close);
	if (oneline && !hard_of(body)) {
		u32 l1 = line(), l2 = line();
		u32 in = indent(CAT(l1, body));
		return group(CAT(open, hd, in, l2, close));
	}
	u32 h1 = hard(), h2 = hard();
	u32 in = indent(CAT(h1, body, la));
	return CAT(open, hd, in, h2, close);
}

static u32 f_block(void) {
	u32 ob = P;
	u32 open = eatk(T_LBRACE);
	return f_block_rest(ob, open, NONE);
}
static u32 f_block_x(int expand) { expand_block = expand; return f_block(); }

/* at a {: does an else follow its } ? */
static int else_after_block(void) {
	u32 q = P; int depth = 0;
	for (; K(q) != T_EOF; q++) {
		if (K(q) == T_LBRACE) depth++;
		else if (K(q) == T_RBRACE && --depth == 0) break;
	}
	q++;
	while (K(q) == T_NL) q++;
	return K(q) == T_ELSE;
}

static u32 f_then_body(void) {
	if (at(T_LBRACE)) return f_block();
	if (at(T_RETURN) || at(T_BREAK) || at(T_CONTINUE) || at(T_SET) || at(T_LET) || (at(T_DIRECTIVE) && K(P + 1) == T_SET)) return f_stmt();
	return f_expr();
}

/* `else` may start the next line */
static int else_ahead(void) {
	u32 q = P;
	while (K(q) == T_NL) q++;
	if (K(q) == T_ELSE) { P = q; return 1; }
	return 0;
}

/* if x as T.{ arms }: one arm a line with their `{` lined up. Arms written on one line stay
   there, with the separators they had, since no separator is needed between arms.
   values: the cases of if x == { 1, 2 { } c'a'..=c'z' { } else { } } */
static u32 f_arms(int values) {
	u32 ob = P;
	u32 open = eatk(T_LBRACE);
	skipnl();
	int multi = !at(T_RBRACE) && line_of(P) != line_of(ob);
	u32 m = beg();
	VEC(u8) commas = {0};
	int first = 1;
	while (!at(T_RBRACE)) {
		u32 k = beg();
		if (!first && TI(P).gap_blank) put(hard());
		int is_else = at(T_ELSE);
		if (is_else) put(eat());
		else if (values) {
			for (;;) {
				put(f_unary());
				if (at(T_DOTDOT) || at(T_DOTDOTEQ)) { put(eat()); put(f_unary()); }
				if (!at(T_COMMA)) break;
				put(eat()); put(sp());
			}
		} else {
			if (!at(T_TIDENT)) fail();
			put(eat());
		}
		if (!at(T_LBRACE)) fail();
		if (!is_else) put(mark());
		put(sp()); put(f_block());
		u8 c = (u8)comma_after();
		vpush(commas, c);
		seps();
		put(endc(k));
		first = 0;
	}
	if (multi) { free(commas.v); return list_doc(open, m, T_RBRACE, 0, 1, 1, 1); }
	u32 n = dstk.n - m;
	u32 *it = xrealloc(NULL, (n ? n : 1) * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	u32 k = beg();
	put(open);
	for (u32 i = 0; i < n; i++) {
		put(i == 0 ? sp() : commas.v[i - 1] ? txt(", ") : sp());
		put(it[i]);
	}
	if (n) put(sp());
	put(eatk(T_RBRACE));
	free(it); free(commas.v);
	return endc(k);
}

/* the else of a block if: else if ... or else { } */
static int in_else;   /* the if being parsed follows an else: its blocks expand too */
static u32 else_part(void) {
	if (!at(T_IF)) return f_block_x(1);
	in_else = 1;
	return f_if(0);
}
static void else_block(void) {
	if (!else_ahead()) return;
	put(sp());
	put(eat());
	put(sp());
	put(else_part());
}

/* then, one statement, and the else if any; chain: inside a then-form else-if chain, whose `else`s all break together */
static u32 f_then_tail(u32 m, int chain) {
	put(sp()); put(eat()); put(sp());
	put(f_then_body());
	u32 head = endc(m);
	if (!else_ahead()) return head;
	u32 k = beg();
	put(line()); put(eat()); put(sp());
	if (at(T_IDENT) && K(P + 1) == T_LBRACE) { put(eat()); put(sp()); }   /* else e { }, the error bound */
	if (at(T_IF)) { in_else = 1; put(f_if(1)); } else put(f_then_body());
	u32 tail = endc(k);
	if (chain) return CAT(head, tail);
	u32 in = indent(tail);
	return group(CAT(head, in));
}

/* chain: inside a then-form else-if chain, whose `else`s all break together */
static u32 f_if(int chain) {
	int after_else = in_else;
	in_else = 0;
	u32 m = beg();
	put(eatk(T_IF));
	put(sp());
	if (at(T_LET)) {
		put(eat()); put(sp());
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT)); put(sp()); put(eatk(T_EQ)); put(sp());
		if (at(T_OWN)) { put(eat()); put(sp()); }
		put(f_expr());
		if (at(T_THEN)) return f_then_tail(m, chain);
		put(sp());
		put(f_block_x(after_else || else_after_block()));
		if (else_ahead()) {
			put(sp()); put(eat()); put(sp());
			if (at(T_IDENT)) { put(eat()); put(sp()); }
			put(else_part());
		}
		return endc(m);
	}
	if (at(T_OWN) && K(P + 1) != T_LPAREN) { put(eat()); put(sp()); }
	else if (at(T_MUT) && K(P + 1) == T_IDENT) { put(eat()); put(sp()); }
	put(f_expr());
	if (at(T_EQEQ) && K(P + 1) == T_LBRACE) { put(sp()); put(eat()); put(sp()); put(f_arms(1)); return endc(m); }
	if (at(T_AS)) {
		put(sp()); put(eat()); put(sp());
		if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { put(eat()); put(eat()); }
		put(f_type_name(0));
		if (at(T_DOT) && K(P + 1) == T_LBRACE) { put(eat()); put(f_arms(0)); return endc(m); }
		if (at(T_AND)) { put(sp()); put(eat()); put(sp()); put(f_expr()); }   /* the guard */
		if (at(T_THEN)) return f_then_tail(m, chain);
		put(sp());
		put(f_block_x(after_else || else_after_block()));
		else_block();
		return endc(m);
	}
	if (at(T_THEN)) return f_then_tail(m, chain);
	put(sp());
	put(f_block_x(after_else || else_after_block()));
	else_block();
	return endc(m);
}

static u32 f_loopish(void) {
	u32 m = beg();
	if (at(T_LOOP)) { put(eat()); put(sp()); put(f_block()); return endc(m); }
	if (at(T_WHILE)) { put(eat()); put(sp()); put(f_expr()); put(sp()); put(f_block()); return endc(m); }
	put(eatk(T_FOR));
	put(sp());
	for (;;) {
		if (at(T_OWN)) { put(eat()); put(sp()); }
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		if (!at(T_COMMA)) break;
		put(eat()); put(sp());
	}
	put(sp()); put(eatk(T_IN)); put(sp());
	put(f_expr());
	put(sp());
	put(f_block());
	return endc(m);
}

/* `use a, b`: use is a plain name, so only `use` followed by a name starts one */
static int at_use(void) { return at(T_IDENT) && K(P + 1) == T_IDENT && !strcmp(dname(), "use"); }
static u32 f_use(void) {
	u32 m = beg();
	put(eat()); put(sp()); put(eatk(T_IDENT));
	while (at(T_COMMA)) { put(eat()); put(sp()); put(eatk(T_IDENT)); }
	return endc(m);
}

static u32 f_stmt(void) {
	u32 m = beg();
	switch (K(P)) {
	case T_LET:
		put(eat()); put(sp());
		if (at(T_MUT) || at(T_OWN)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		if (at(T_COLON)) { put(eat()); put(sp()); put(f_type()); }
		put(sp()); put(eatk(T_EQ)); put(sp());
		put(f_expr());
		return endc(m);
	case T_DIRECTIVE:   /* #unsafe set */
		if (K(P + 1) != T_SET) break;
		put(eat()); put(sp());
		/* fall through */
	case T_SET:
		put(eat()); put(sp());
		put(f_unary());
		put(sp()); put(eat()); put(sp());
		put(f_expr());
		return endc(m);
	case T_IF: return f_if(0);
	case T_LOOP: case T_WHILE: case T_FOR: return f_loopish();
	case T_ARENA: put(eat()); put(sp()); put(f_block()); return endc(m);
	case T_BREAK: case T_CONTINUE:
		put(eat());
		if (at(T_IDENT)) { put(sp()); put(eat()); }
		return endc(m);
	case T_RETURN:
		put(eat());
		if (!at(T_NL) && !at(T_RBRACE) && !at(T_SEMI) && !at(T_ELSE) && !at(T_COMMA) && !at(T_EOF)) { put(sp()); put(f_expr()); }
		return endc(m);
	case T_LBRACE: return f_block();
	case T_IDENT:
		if (at_use()) return f_use();
		if (K(P + 1) == T_COLON && (K(P + 2) == T_LOOP || K(P + 2) == T_WHILE || K(P + 2) == T_FOR)) {
			put(eat()); put(eat()); put(sp()); put(f_loopish());
			return endc(m);
		}
		break;
	}
	return f_expr();
}

/* ---- declarations ---- */

static u32 f_decl(void) {
	u32 m = beg();
	for (;;) {
		if (at(T_DIRECTIVE)) {
			const char *d = dname();
			if (!strcmp(d, "#unsafe") || !strcmp(d, "#builtin") || !strcmp(d, "#packed")) { put(eat()); put(sp()); continue; }
			if (!strcmp(d, "#link")) {
				put(eat()); put(eatk(T_LPAREN)); put(eatk(T_STR)); put(eatk(T_RPAREN)); put(sp());
				continue;
			}
			if (!strcmp(d, "#library") || !strcmp(d, "#framework") || !strcmp(d, "#c_source")) {
				/* no trailing comma here: the parser wants a key after every comma */
				put(eat());
				u32 open = eatk(T_LPAREN);
				u32 k = beg();
				put(eatk(T_STR));
				while (at(T_COMMA)) {
					u32 prev = dstk.v[--dstk.n];
					u32 c = drop();
					put(CAT(prev, c));
					u32 j = beg();
					put(eatk(T_IDENT)); put(sp()); put(eatk(T_EQ)); put(sp()); put(eat());
					put(endc(j));
				}
				put(list_doc(open, k, T_RPAREN, 0, 0, 0, 0));
				return endc(m);
			}
			fail();
		}
		if (at(T_PUB)) { put(eat()); put(sp()); continue; }
		break;
	}
	if (at(T_OWN) && (K(P + 1) == T_STRUCT || K(P + 1) == T_UNION || K(P + 1) == T_ERROR)) { put(eat()); put(sp()); }
	switch (K(P)) {
	case T_FN:
		put(eat()); put(sp()); put(eatk(T_IDENT));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		put(f_params());
		if (at(T_ARROW)) { put(sp()); put(eat()); put(sp()); put(f_type()); }
		if (at(T_LBRACE)) { put(sp()); put(f_block()); }
		return endc(m);
	case T_STRUCT:
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		if (at(T_LBRACE)) { put(sp()); put(f_fields()); }
		return endc(m);
	case T_UNION: {
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		put(sp());
		u32 ob = P;
		u32 open = eatk(T_LBRACE);
		skipnl();
		int force = !at(T_RBRACE) && line_of(P) != line_of(ob);
		u32 k = beg();
		int first = 1;
		while (!at(T_RBRACE)) {
			u32 j = beg();
			if (!first && TI(P).gap_blank) put(hard());
			put(eatk(T_TIDENT));
			if (at(T_COLON)) { put(eat()); put(mark()); put(sp()); put(f_type()); }
			else if (at(T_LBRACE)) { put(sp()); put(f_fields()); }
			comma_after();
			seps();
			put(endc(j));
			first = 0;
		}
		put(list_doc(open, k, T_RBRACE, 1, 1, force, 0));
		return endc(m);
	}
	case T_ERROR:
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_EQ)) {
			put(sp()); put(eat()); put(sp());
			for (;;) {
				if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { put(eat()); put(eat()); }
				put(f_type_name(0));
				if (!at(T_PIPE)) break;
				put(sp()); put(eat()); put(sp());
			}
		} else if (at(T_LBRACE)) { put(sp()); put(f_fields()); }
		return endc(m);
	case T_LET:
		put(eat()); put(sp());
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		if (at(T_COLON)) { put(eat()); put(sp()); put(f_type()); }
		put(txt("\x01"));   /* consecutive globals line up their = */
		put(sp()); put(eatk(T_EQ)); put(sp());
		put(f_expr());
		return endc(m);
	case T_EXTERN:
		put(eat()); put(sp()); put(eatk(T_FN)); put(sp()); put(eatk(T_IDENT));
		put(f_params());
		if (at(T_ARROW)) { put(sp()); put(eat()); put(sp()); put(f_type()); }
		return endc(m);
	case T_IDENT:
		if (at_use()) return f_use();
		break;
	case T_IMPORT:
		put(eat()); put(sp()); put(eatk(T_STR));
		if (at(T_AS)) { put(sp()); put(eat()); put(sp()); put(eatk(T_IDENT)); }
		return endc(m);
	}
	fail();
	return NONE;
}

static u32 f_module(u32 first) {
	P = first;
	u32 m = beg();
	u32 n = 0;
	skipnl();
	seps();
	while (!at(T_EOF)) {
		u32 k = beg();
		if (n > 0) { put(hard()); if (TI(P).gap_blank) put(hard()); }
		put(lead(P, 1));
		put(f_decl());
		seps();
		put(endc(k));
		n++;
	}
	TokInfo *e = &TI(P);
	if (e->nlead && !e->lead_used) {
		e->lead_used = 1;
		for (u32 c = e->lead; c < e->lead + e->nlead; c++) {
			if (n > 0 || c > e->lead) { put(hard()); if (coms.v[c].blank) put(hard()); }
			put(txtn(cpool.v + coms.v[c].at, coms.v[c].len));
		}
		n++;
	}
	if (n) put(hard());
	return endc(m);
}

/* ---- printing ---- */

typedef struct { u32 ind; u8 brk; u32 d; } Cmd;
static VEC(Cmd) cs, fq, suf;
static VEC(char) out;

/* columns of s[0..n), markers not counted; *nl: it holds a newline, the width is up to it */
static u32 dwidth(const char *s, u32 n, int *nl) {
	u32 w = 0;
	*nl = 0;
	for (u32 i = 0; i < n; i++) {
		u8 c = (u8)s[i];
		if (c == '\n') { *nl = 1; return w; }
		if (c == AL || c == CM || (c & 0xc0) == 0x80) continue;
		w++;
	}
	return w;
}

/* does cmd, flat, and what follows it up to the next line break fit in w columns? */
static int fits(Cmd first, int w) {
	fq.n = 0;
	vpush(fq, first);
	u32 ri = cs.n;
	while (w >= 0) {
		if (!fq.n) { if (!ri) return 1; vpush(fq, cs.v[--ri]); continue; }
		Cmd c = fq.v[--fq.n];
		Doc d = docs.v[c.d];
		switch (d.kind) {
		case D_TEXT: { int nl; w -= (int)dwidth(pool.v + d.a, d.b, &nl); if (nl) return w >= 0; break; }
		case D_CAT: for (u32 i = d.b; i-- > 0;) { Cmd x = {c.ind, c.brk, kids.v[d.a + i]}; vpush(fq, x); } break;
		case D_INDENT: { Cmd x = {c.ind, c.brk, d.a}; vpush(fq, x); break; }
		case D_GROUP: { Cmd x = {c.ind, (u8)(d.hard ? 1 : c.brk), d.a}; vpush(fq, x); break; }
		case D_LINE: if (c.brk) return 1; w--; break;
		case D_SOFT: if (c.brk) return 1; break;
		case D_HARD: return 1;
		case D_IFBREAK: { u32 x = c.brk ? d.a : d.b; if (x != NONE) { Cmd y = {c.ind, c.brk, x}; vpush(fq, y); } break; }
		case D_CHOICE: { Cmd x = {c.ind, c.brk, d.a}; vpush(fq, x); break; }
		}
	}
	return 0;
}

static void emit(const char *s, u32 n) { vgrow(out, n); memcpy(out.v + out.n, s, n); out.n += n; }

static void print_doc(u32 root) {
	out.n = 0; cs.n = 0; suf.n = 0;
	Cmd r = {0, 1, root};
	vpush(cs, r);
	u32 pos = 0;
	for (;;) {
		if (!cs.n) {
			if (!suf.n) break;
			for (u32 i = suf.n; i-- > 0;) vpush(cs, suf.v[i]);
			suf.n = 0;
			continue;
		}
		Cmd c = cs.v[--cs.n];
		Doc d = docs.v[c.d];
		switch (d.kind) {
		case D_TEXT: {
			emit(pool.v + d.a, d.b);
			const char *s = pool.v + d.a;
			u32 last = NONE;
			for (u32 i = 0; i < d.b; i++) if (s[i] == '\n') last = i;
			int nl;
			if (last == NONE) pos += dwidth(s, d.b, &nl);
			else pos = dwidth(s + last + 1, d.b - last - 1, &nl);
			break;
		}
		case D_CAT: for (u32 i = d.b; i-- > 0;) { Cmd x = {c.ind, c.brk, kids.v[d.a + i]}; vpush(cs, x); } break;
		case D_INDENT: { Cmd x = {c.ind + IND, c.brk, d.a}; vpush(cs, x); break; }
		case D_GROUP: {
			Cmd x = {c.ind, 0, d.a};
			if (d.hard) x.brk = 1;
			else if (c.brk) x.brk = !fits(x, (int)WIDTH - (int)pos);
			vpush(cs, x);
			break;
		}
		case D_LINE: case D_SOFT:
			if (!c.brk) { if (d.kind == D_LINE) { emit(" ", 1); pos++; } break; }
			/* fall through */
		case D_HARD:
			if (suf.n) {
				vpush(cs, c);
				for (u32 i = suf.n; i-- > 0;) vpush(cs, suf.v[i]);
				suf.n = 0;
				break;
			}
			while (out.n && out.v[out.n - 1] == ' ') out.n--;
			emit("\n", 1);
			for (u32 i = 0; i < c.ind; i++) emit(" ", 1);
			pos = c.ind;
			break;
		case D_IFBREAK: { u32 x = c.brk ? d.a : d.b; if (x != NONE) { Cmd y = {c.ind, c.brk, x}; vpush(cs, y); } break; }
		case D_SUFFIX: { Cmd x = {c.ind, c.brk, d.a}; vpush(suf, x); break; }
		case D_CHOICE: {
			Cmd flat = {c.ind, 0, d.a}, hug = {c.ind, 1, d.b}, broken = {c.ind, 1, d.a};
			int room = (int)WIDTH - (int)pos;
			if (!c.brk || (!hard_of(d.a) && fits(flat, room))) vpush(cs, flat);
			else if (fits(hug, room)) vpush(cs, hug);
			else vpush(cs, broken);
			break;
		}
		}
	}
	while (out.n && out.v[out.n - 1] == ' ') out.n--;
}

/* Lines up the text after marker mk on runs of lines. Alignment (gap 0): consecutive lines that
   all hold the marker, at one indentation; the text before it is padded. Comments (gap > 0):
   consecutive non-blank lines at one indentation, of which those with the marker line up, at
   least gap spaces after their trimmed code. */
static void align_pass(char mk, int gap) {
	VEC(u32) ls = {0};
	vpush(ls, 0);
	for (u32 i = 0; i < out.n; i++) if (out.v[i] == '\n') vpush(ls, i + 1);
	u32 nl = ls.n;
	VEC(char) o = {0};
	u32 *pre = xcalloc((nl + 1) * sizeof(u32));    /* bytes before the marker, trimmed */
	u32 *wid = xcalloc((nl + 1) * sizeof(u32));    /* its columns */
	u32 *ind = xcalloc((nl + 1) * sizeof(u32));
	int *has = xcalloc((nl + 1) * sizeof(int));
	for (u32 l = 0; l < nl; l++) {
		u32 s = ls.v[l], e = l + 1 < nl ? ls.v[l + 1] - 1 : out.n;
		char *p = memchr(out.v + s, mk, e - s);
		u32 k = s;
		while (k < e && out.v[k] == ' ') k++;
		ind[l] = k - s;
		if (!p) continue;
		has[l] = 1;
		u32 q = (u32)(p - out.v);
		if (gap) while (q > s && out.v[q - 1] == ' ') q--;
		pre[l] = q - s;
		int dummy;
		wid[l] = dwidth(out.v + s, q - s, &dummy);
	}
	for (u32 l = 0; l < nl;) {
		u32 s = ls.v[l], e = l + 1 < nl ? ls.v[l + 1] - 1 : out.n;
		if (!has[l]) {
			for (u32 i = s; i < e; i++) vpush(o, out.v[i]);
			if (l + 1 < nl) vpush(o, '\n');
			l++;
			continue;
		}
		u32 r = l + 1;
		if (!gap) while (r < nl && has[r] && ind[r] == ind[l]) r++;
		else {
			for (u32 x = l + 1; x < nl; x++) {
				u32 xs = ls.v[x], xe = x + 1 < nl ? ls.v[x + 1] - 1 : out.n;
				if (xe == xs || ind[x] != ind[l]) break;
				if (has[x]) r = x + 1;
			}
		}
		u32 col = 0;
		for (u32 x = l; x < r; x++) if (has[x] && wid[x] > col) col = wid[x];
		col += (u32)gap;
		for (u32 x = l; x < r; x++) {
			u32 xs = ls.v[x], xe = x + 1 < nl ? ls.v[x + 1] - 1 : out.n;
			if (!has[x]) {
				for (u32 i = xs; i < xe; i++) vpush(o, out.v[i]);
				if (x + 1 < nl) vpush(o, '\n');
				continue;
			}
			for (u32 i = xs; i < xs + pre[x]; i++) vpush(o, out.v[i]);
			for (u32 i = wid[x]; i < col; i++) vpush(o, ' ');
			char *p = memchr(out.v + xs, mk, xe - xs);
			for (u32 i = (u32)(p - out.v) + 1; i < xe; i++) vpush(o, out.v[i]);
			if (x + 1 < nl) vpush(o, '\n');
		}
		l = r;
	}
	free(out.v);
	out.v = o.v; out.n = o.n; out.cap = o.cap;
	free(ls.v); free(pre); free(wid); free(ind); free(has);
}

/* ---- one file ---- */

/* the tokens of a module, normalized: , ; and newlines are one separator, none next to a bracket */
typedef struct { int k; const char *s; u32 n; } NTok;
typedef VEC(NTok) VecNTok;
static void norm_tokens(u32 mi, VecNTok *v) {
	Module *md = &mods.v[mi];
	v->n = 0;
	for (u32 i = md->tok_first; i < md->tok_end; i++) {
		int k = K(i);
		if (k == T_COMMA || k == T_SEMI) k = T_NL;
		if (k == T_NL) {
			if (!v->n) continue;
			int pk = v->v[v->n - 1].k;
			if (pk == T_NL || pk == T_LPAREN || pk == T_LBRACK || pk == T_LBRACE) continue;
		}
		/* a newline before else is no separator: the parser looks past it */
		if ((k == T_RPAREN || k == T_RBRACK || k == T_RBRACE || k == T_EOF || k == T_ELSE) && v->n && v->v[v->n - 1].k == T_NL) v->n--;
		NTok t = {k, md->src + toks.v[i].off, k == T_NL ? 0 : tok_end(md->src, md->src_len, i) - toks.v[i].off};
		vpush(*v, t);
	}
}

extern int parse_no_embed;
static u32 add_module(const char *path, char *src, u32 len) {
	parse_no_embed = 1;
	Module m = {0};
	m.src = src;
	m.src_len = len;
	m.path = xstrdup(path);
	m.name = intern_c("fmt");
	m.unit = mods.n;
	vpush(mods, m);
	u32 mi = mods.n - 1;
	lex_module(mi);
	if (!n_errors) parse_module(mi);
	return mi;
}

/* formats src; 0 and the result in *res, or 1 after printing why not. quiet: 2 for a file that
   does not parse, without its errors */
static int fmt_source(const char *path, char *src, u32 len, char **res, u32 *res_len, int quiet) {
	n_errors = 0;
	int errs = 0;
	errors_quiet = quiet;
	u32 mi = add_module(path, src, len);
	errors_quiet = 0;
	if (n_errors > errs) { if (!quiet) return 1; n_errors = 0; return 2; }
	Module *md = &mods.v[mi];
	S = md->src; SN = md->src_len;
	scan_comments(S, SN, md->tok_first, md->tok_end);
	VEC(char) in_coms = {0};
	for (u32 i = 0; i < cpool.n; i++) vpush(in_coms, cpool.v[i]);
	u32 in_ncoms = coms.n;
	docs.n = 0; kids.n = 0; dstk.n = 0; pool.n = 0;
	no_fill_args = 0;
	if (setjmp(fail_jmp)) {
		u32 l, c;
		tok_pos(fail_tok, &l, &c);
		fprintf(stderr, "%s:%u:%u: pomar fmt cannot format this (%s); the file is left as it is\n", path, l, c, tok_name(K(fail_tok)));
		free(in_coms.v);
		return 1;
	}
	u32 root = f_module(md->tok_first);
	if (!at(T_EOF)) fail();
	for (u32 i = md->tok_first; i < md->tok_end; i++)
		if (K(i) != T_NL && ((TI(i).nlead && !TI(i).lead_used) || (TI(i).trail != NONE && !TI(i).trail_used))) { P = i; fail(); }
	print_doc(root);
	while (out.n && out.v[out.n - 1] == '\n') out.n--;
	if (out.n) emit("\n", 1);
	align_pass(AL, 0);
	align_pass(CM, CGAP);
	{	/* a marker the passes did not use (a second one on a line) */
		u32 o = 0;
		for (u32 i = 0; i < out.n; i++) if (out.v[i] != AL && out.v[i] != CM) out.v[o++] = out.v[i];
		out.n = o;
	}
	/* the check: the result parses, with the same tokens and comments */
	char *r = xrealloc(NULL, out.n + 1);
	memcpy(r, out.v, out.n);
	r[out.n] = 0;
	u32 rn = out.n;
	u32 mo = add_module(path, r, rn);
	int bad = n_errors > errs;
	if (bad) n_errors = errs;
	VecNTok a = {0}, b = {0};
	if (!bad) {
		norm_tokens(mi, &a);
		norm_tokens(mo, &b);
		for (u32 i = 0; !bad && i < a.n && i < b.n; i++)
			if (a.v[i].k != b.v[i].k || a.v[i].n != b.v[i].n || memcmp(a.v[i].s, b.v[i].s, a.v[i].n)) {
				bad = 2;
				if (getenv("POMAR_FMT_DEBUG"))   /* where the tokens part, for fixing the formatter */
					fprintf(stderr, "token %u: was %s '%.*s' at byte %u, now %s '%.*s' at byte %u\n", i, tok_name(a.v[i].k), (int)a.v[i].n, a.v[i].s,
						(u32)(a.v[i].s - mods.v[mi].src), tok_name(b.v[i].k), (int)b.v[i].n, b.v[i].s, (u32)(b.v[i].s - mods.v[mo].src));
			}
	}
	if (!bad && a.n != b.n) bad = 2;
	if (!bad) {
		scan_comments(mods.v[mo].src, mods.v[mo].src_len, mods.v[mo].tok_first, mods.v[mo].tok_end);
		if (coms.n != in_ncoms || cpool.n != in_coms.n || memcmp(cpool.v, in_coms.v, cpool.n)) bad = 3;
	}
	free(a.v); free(b.v); free(in_coms.v);
	if (bad) {
		fprintf(stderr, "%s: pomar fmt made a mistake (%s); the file is left as it is\n", path,
			bad == 1 ? "the result does not parse" : bad == 2 ? "the tokens changed" : "the comments changed");
		return 1;
	}
	*res = r;
	*res_len = rn;
	return 0;
}

static char *slurp(FILE *f, u32 *len) {
	VEC(char) b = {0};
	char buf[65536];
	size_t k;
	while ((k = fread(buf, 1, sizeof buf, f)) > 0) { vgrow(b, (u32)k); memcpy(b.v + b.n, buf, k); b.n += (u32)k; }
	vpush(b, 0);
	*len = b.n - 1;
	return b.v;
}

static int check_only, n_changed, n_failed;

/* in_dir: found walking a folder, where a file that does not parse is skipped without a word */
static void fmt_path(const char *path, int in_dir) {
	FILE *f = fopen(path, "rb");
	if (!f) { fprintf(stderr, "pomar fmt: cannot read %s\n", path); n_failed++; return; }
	u32 len;
	char *src = slurp(f, &len);
	fclose(f);
	char *res; u32 rn;
	int r = fmt_source(path, src, len, &res, &rn, in_dir);
	if (r == 2) return;
	if (r) { n_failed++; return; }
	if (rn == len && !memcmp(res, src, len)) return;
	n_changed++;
	printf("%s\n", path);
	if (check_only) return;
	char tmp[8192];
	snprintf(tmp, sizeof tmp, "%s.fmt-tmp", path);
	FILE *o = fopen(tmp, "wb");
	if (!o || fwrite(res, 1, rn, o) != rn || fclose(o) != 0 || rename(tmp, path) != 0) {
		fprintf(stderr, "pomar fmt: cannot write %s\n", path);
		remove(tmp);
		n_failed++;
	}
}

static int ends_pmr(const char *s) { size_t n = strlen(s); return n > 4 && !strcmp(s + n - 4, ".pmr"); }
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* every .pmr file under dir, in name order; folders starting with . are skipped */
static void fmt_dir(const char *dir) {
	DIR *d = opendir(dir);
	if (!d) { fprintf(stderr, "pomar fmt: cannot read %s\n", dir); n_failed++; return; }
	VEC(char *) names = {0};
	struct dirent *e;
	while ((e = readdir(d))) { if (e->d_name[0] != '.') { char *s = xstrdup(e->d_name); vpush(names, s); } }
	closedir(d);
	if (names.n) qsort(names.v, names.n, sizeof(char *), cmp_str);
	for (u32 i = 0; i < names.n; i++) {
		char p[8192];
		snprintf(p, sizeof p, "%s/%s", dir, names.v[i]);
		struct stat st;
		if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) fmt_dir(p);
		else if (ends_pmr(names.v[i])) fmt_path(p, 1);
		free(names.v[i]);
	}
	free(names.v);
}

/* The library (api.c): src formatted into *res, 0; 1 when it does not parse or cannot be formatted.
   What it lexes and parses is taken back off, so a loaded program stays as it was. */
int fmt_text(const char *src, u32 len, char **res, u32 *res_len) {
	u32 ntoks = toks.n, nvals = tok_val.n, nnums = nums.n, nmods = mods.n, nerr = n_errors, ndiag = diags.n, nn, ne, ng;
	parse_marks(&nn, &ne, &ng);
	int collect = diag_collect, pu = parsed_use;
	diag_collect = 0;
	char *copy = xrealloc(NULL, (size_t)len + 1); memcpy(copy, src, len); copy[len] = 0;
	*res = NULL;
	int r = fmt_source("<buffer>", copy, len, res, res_len, 1);
	for (u32 i = nmods; i < mods.n; i++) {
		if (mods.v[i].src != *res) free(mods.v[i].src);
		free(mods.v[i].path); free(mods.v[i].line_start);
	}
	mods.n = nmods; toks.n = ntoks; tok_val.n = nvals; nums.n = nnums;
	parse_truncate(nn, ne, ng);
	parsed_use = pu;
	for (u32 i = ndiag; i < diags.n; i++) free(diags.v[i].msg);
	diags.n = ndiag; n_errors = nerr; diag_collect = collect;
	if (r && *res) { free(*res); *res = NULL; }
	return r != 0;
}

int fmt_main(int argc, char **argv) {
	int use_stdin = 0, npaths = 0;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) check_only = 1;
		else if (!strcmp(argv[i], "--stdin")) use_stdin = 1;
		else if (argv[i][0] == '-') {
			fprintf(stderr, "usage: pomar fmt [--check] [file.pmr|dir ...]   rewrite the files in place (default: .)\n"
				"       pomar fmt --stdin                        format standard input to standard output\n");
			return 2;
		} else npaths++;
	}
	if (use_stdin) {
		u32 len;
		char *src = slurp(stdin, &len);
		char *res; u32 rn;
		if (fmt_source("<stdin>", src, len, &res, &rn, 0)) return 1;
		fwrite(res, 1, rn, stdout);
		return 0;
	}
	if (!npaths) fmt_dir(".");
	for (int i = 0; i < argc; i++) {
		if (argv[i][0] == '-') continue;
		struct stat st;
		if (stat(argv[i], &st) == 0 && S_ISDIR(st.st_mode)) fmt_dir(argv[i]);
		else fmt_path(argv[i], 0);
	}
	return n_failed || (check_only && n_changed) ? 1 : 0;
}
