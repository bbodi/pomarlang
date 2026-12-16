/* pomar fmt: the one formatter, with no options.
 *
 * A file is lexed and parsed by the compiler's own front end first, so only code that parses is
 * touched. The parser records each declaration and statement form, type and operand bounds, and
 * the syntax choices that affect spacing. The layout routines use these and the original tokens
 * to build a document of text, line breaks and groups, printed at WIDTH columns: a
 * group goes on one line when it fits, else every line break in it breaks. Lists and operator
 * chains are not width groups: they keep the one line or the broken shape they were written in
 * (list_doc, chain_group). Comments ride on the
 * tokens they follow or precede. Alignment is a pass over the printed lines, on marker bytes the
 * document leaves in them. Before anything is written the result is lexed and parsed again: it
 * must parse, and its tokens and comments must be the input's. A then-form if that did not fit on
 * one line is then put in blocks and the file formatted once more (then_blocks). */
#include "ast.h"
#include "fmt.h"
#include "os.h"
#include <setjmp.h>
#include <sys/stat.h>

#define WIDTH 120
#define WIDTH_RUN 140   /* a one-line function or type in a run of them: breaking it would split the run, and the doc comment over it */
#define IND 4
#define CGAP 3          /* spaces between code and a trailing comment, at least */
#define OUTLIER 16      /* a line this much wider than the rest of its run is not lined up with it */
#define AL '\x01'       /* align what follows with the same marker on the lines around */
#define CM '\x02'       /* a trailing comment starts here */
#define AL_LINK '\x03'  /* like AL, for #link attributes: they line up with each other only */
#define AL_SET '\x04'   /* before the = of a let or set: a run with one operator lines it up */
/* on a one-line then-form if that is the value of a let or set: the condition's operator, then, and else */
#define AL_OP '\x05'
#define AL_THEN '\x06'
#define AL_ELSE '\x07'
#define AL_DEF '\x0e'   /* before the = of a parameter's default, after its type lined up */
#define AL_RET '\x0f'   /* before the -> of a function: consecutive one-line functions line it up */
#define AL_PAREN '\x10' /* before the ( of a function's parameters, lined up with the -> */
#define AL_BODY '\x11'  /* before the { of a function with a ->, lined up with it */
#define AL_TLIST '\x12' /* before a function's [type parameters], or its ( without them: the names line up */
#define AL_PTYPE '\x13' /* before a parameter's type: a run keeps to parameters all with a default or all without */
#define AL_ARG '\x14'   /* before each argument of a call that is a whole statement, on one line: runs of them line up in columns */
#define AL_ORELSE '\x15' /* before the orelse of a one-line statement: runs of them line up */
#define AL_TYPE '\x16'  /* before the { of a struct, enum or error: consecutive one-line ones line it up */
#define IS_MARK(c) (((c) >= AL && (c) <= AL_ELSE) || ((c) >= AL_DEF && (c) <= AL_TYPE))

/* ---- the document ---- */

enum { D_TEXT, D_CAT, D_GROUP, D_INDENT, D_LINE, D_SOFT, D_HARD, D_IFBREAK, D_SUFFIX, D_BREAK, D_RAW };
/* TEXT: a = offset in pool, b = length. CAT: a = first kid, b = count. GROUP, INDENT, SUFFIX:
   a = the doc. IFBREAK: a = broken, b = flat (either NONE). LINE is a space when flat, SOFT
   nothing, HARD always breaks. SUFFIX waits for the end of the line (trailing comments). BREAK
   breaks the groups around it. RAW: a = index in raws, a raw string whose lines move with its code line.
   hard: the doc holds a HARD or a BREAK, so its groups break. */
typedef struct { u8 kind, hard; u32 a, b; } Doc;
static VEC(Doc) docs;
static VEC(u32) kids, dstk;
static VEC(char) pool;
/* a raw string closed by """ alone on its line: text in pool, and the indentation of the source line it starts on */
typedef struct { u32 at, len, old; } Raw;
static VEC(Raw) raws;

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
static u32 wide_group(u32 d) { return mkdoc(D_GROUP, d, 1, hard_of(d)); }   /* b: fits at WIDTH_RUN */
static u32 flat_group(u32 d) { return mkdoc(D_GROUP, d, 2, hard_of(d)); }   /* b 2: never breaks */
/* b 4: its own line breaks stay flat, but the groups inside still break when they do not fit */
static u32 line_group(u32 d) { return mkdoc(D_GROUP, d, 4, hard_of(d)); }
/* b 3: always broken, but unlike a hard doc it lets the groups around it stay on one line */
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

static u32 tok_end(u32 token) { return toks.v[token].off + tok_len(token); }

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
		u32 e = tok_end(i);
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
/* a raw string whose closing """ stands alone on its line: the lexer strips that indentation from every line,
   so all its lines can move together. Its source line's indentation, or NONE for any other string. */
static u32 raw_line_indent(u32 o, u32 e) {
	if (e < o + 6 || S[o + 1] != '"' || S[o + 2] != '"') return NONE;
	u32 c = e - 3;
	while (c > o + 3 && (S[c - 1] == ' ' || S[c - 1] == '\t')) c--;
	if (c == e - 3 || S[c - 1] != '\n') return NONE;
	u32 ls = o;
	while (ls > 0 && S[ls - 1] != '\n') ls--;
	u32 w = 0;
	while (S[ls + w] == ' ' || S[ls + w] == '\t') w++;
	return w;
}
static u32 tok_text(u32 i) {
	u32 o = toks.v[i].off, e = tok_end(i);
	u32 old = K(i) == T_STR ? raw_line_indent(o, e) : NONE;
	if (old == NONE) return txtn(S + o, e - o);
	u32 t = txtn(S + o, e - o);
	Raw r = {docs.v[t].a, e - o, old};
	vpush(raws, r);
	docs.v[t].kind = D_RAW; docs.v[t].a = raws.n - 1;
	return t;
}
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

static u32 end_line(u32 t) {
	u32 n = line_of(t);
	for (u32 p = toks.v[t].off; p < tok_end(t); p++) n += S[p] == '\n';
	return n;
}
/* The list from bracket ob to bracket cb was written broken: a line break after ob, after a
   separator, or before cb. A line break inside an item does not count. */
static int written_broken(u32 ob, u32 cb) {
	u32 prev = ob;
	int depth = 0;
	for (u32 q = ob + 1; q <= cb; q++) {
		int k = K(q);
		if (k == T_NL) {
			if (depth == 0 && S[toks.v[q].off] == '\n') return 1;
			continue;   /* the lexer also ends the line before every } */
		}
		if (depth == 0) {
			int edge = prev == ob || K(prev) == T_COMMA || K(prev) == T_SEMI || q == cb;
			if (edge && line_of(q) != end_line(prev)) return 1;
		}
		if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE) depth++;
		else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) depth--;
		if (depth == 0) prev = q;
	}
	return 0;
}

/* The items pushed since m, between the bracket ob (printed as open) and the closing token
   close_k. Written on one line, they stay on one line at any width. Written broken, they go one
   item a line, indented, with a comma after every item. sep_flat: the comma only when flat (match
   arms). brace: a space inside the brackets when flat. force: always broken. A broken list breaks
   the groups around it, as a block of statements does. */
static u32 list_doc(u32 ob, u32 open, u32 m, int close_k, int trailing, int brace, int force, int sep_flat) {
	if (!at(close_k)) fail();
	int broken = force || written_broken(ob, P);
	u32 n = dstk.n - m;
	u32 *it = xrealloc(NULL, (n ? n : 1) * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	u32 ci = P++;
	u32 la = lead_after(ci);
	u32 ct = tok_text(ci), ctr = trail(ci);
	u32 close = CAT(ct, ctr);
	if (!n && la == NONE) { free(it); return CAT(open, close); }
	u32 k = beg();
	if (!broken) {
		/* what is inside an item (an operator chain, a block) breaks by its own rules. No indentation: a block written across lines in an item keeps the indentation of its line. */
		if (brace) put(sp());
		for (u32 i = 0; i < n; i++) { put(it[i]); if (i + 1 < n) put(txt(", ")); }
		if (brace) put(sp());
		free(it);
		return line_group(CAT(open, endc(k), close));
	}
	put(brace ? line() : soft());
	for (u32 i = 0; i < n; i++) {
		put(it[i]);
		if (i + 1 < n) { put(sep_flat ? ifbreak(NONE, txt(",")) : txt(",")); put(line()); }
	}
	if (n && trailing && !sep_flat) put(ifbreak(txt(","), NONE));
	put(la);
	u32 inner = endc(k);
	free(it);
	u32 in = indent(inner), end = brace ? line() : soft();
	return group(CAT(open, in, end, close, brk()));
}

/* ---- types ---- */

static u32 f_type(void);
static u32 f_expr(void);
static u32 f_unary(void);
static u32 f_stmt(void);
static u32 f_block(void);
static u32 f_if(int chain);
static u32 f_params(void);

static VEC(LayoutToken) layout;
static int role_at(u32 token) { return layout.v[token - base].role; }
static int form_at(u32 token) { return (int)layout.v[token - base].form - 1; }

/* item, its comma dropped (the list prints its own); 0 when no comma followed */
static int comma_after(void) {
	if (!at(T_COMMA)) return 0;
	put(drop());
	return 1;
}

/* [ types ] or ( types ): type parameters and arguments. No trailing comma after ( types ):
   the parser tells Map[Str, int].with_cap from a struct literal by a type after each comma. */
static u32 f_type_list(int close_k) {
	u32 ob = P;
	u32 open = eat();
	u32 m = beg();
	while (!at(close_k)) {
		u32 k = beg();
		put(f_type());
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(ob, open, m, close_k, close_k == T_RBRACK, 0, 0, 0);
}

static u32 f_type_name(int with_args) {
	u32 m = beg();
	put(eatk(T_TIDENT));
	while (at(T_DOT) && K(P + 1) == T_TIDENT) { put(eat()); put(eat()); }
	if (with_args && role_at(P) == LAYOUT_TYPE_ARGUMENTS) put(f_type_list(T_RBRACK));
	return endc(m);
}

/* { [pub] name: type, ... }: struct and error fields, an anonymous struct, a variant's fields */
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
	return list_doc(ob, open, m, T_RBRACE, 1, 1, force, 0);
}

static u32 f_fn_params(void);
/* The compiler has delimited the type, including every nested return type. Only
   lists need their own layout groups. Prefixes and names print in source order. */
static u32 f_type(void) {
	u32 end = layout.v[P - base].value_end, m = beg();
	if (end <= P) fail();
	while (P < end) {
		int kind = K(P), role = role_at(P);
		if (role == LAYOUT_TYPE_ARGUMENTS) put(f_type_list(T_RBRACK));
		else if (kind == T_LBRACE) put(f_fields());
		else if (kind == T_LPAREN && K(P - 1) == T_FN) put(f_fn_params());
		else if (kind == T_DIRECTIVE && !strcmp(dname(), "#enum_count")) put(f_expr());   /* the length in [#enum_count(E)]T */
		else if (kind == T_DIRECTIVE && !strcmp(dname(), "#uint_for_bits")) { put(eat()); put(eatk(T_LPAREN)); put(f_expr()); put(eatk(T_RPAREN)); }
		else if (kind == T_LPAREN && K(P - 1) == T_DIRECTIVE && K(P + 1) != T_DOTDOT) put(f_params());
		else {
			/* a ( that follows neither fn nor #block groups: ?(T | E) */
			int around = kind == T_PIPE || kind == T_ARROW;
			int space = around || role == LAYOUT_TYPE_PREFIX || kind == T_OWN || kind == T_MUT || kind == T_STRUCT ||
				(kind == T_DIRECTIVE && (!strcmp(dname(), "#alloc") || !strcmp(dname(), "#unsafe")));
			if (around) put(sp());
			put(eat());
			if (space && P < end) put(sp());
		}
	}
	return endc(m);
}

/* the parameters of a *fn type: ( [mut] [name:] type, ... ); own before a type is part of the type, as in parse_fn_type */
static u32 f_fn_params(void) {
	u32 ob = P;
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (at(T_MUT) || (at(T_OWN) && K(P + 1) == T_IDENT && K(P + 2) == T_COLON)) { put(eat()); put(sp()); }
		if (at(T_IDENT) && K(P + 1) == T_COLON) { put(eat()); put(eat()); put(sp()); }
		put(f_type());
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(ob, open, m, T_RPAREN, 1, 0, 0, 0);
}

/* ( [own|mut] name: type [= default], ... ) */
static u32 f_params(void) {
	u32 ob = P;
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (at(T_OWN) || at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		put(eatk(T_COLON));
		put(ifbreak(txt("\x13"), NONE));
		put(sp());
		put(f_type());
		if (at(T_EQ)) { put(ifbreak(txt("\x0e"), NONE)); put(sp()); put(eat()); put(sp()); put(f_expr()); }
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(ob, open, m, T_RPAREN, 1, 0, 0, 0);
}

/* ---- expressions ---- */

/* the argument whose first token is first: the parser marks a named one on its name token */
static int is_named_arg(u32 first) { return role_at(first) == LAYOUT_NAMED_ARG; }
/* one past that argument: a named argument's span is kept in value_end, a positional one's in end */
static u32 arg_end(u32 first) {
	LayoutToken *arg = &layout.v[first - base];
	return is_named_arg(first) ? arg->value_end : arg->end;
}

/* the ) that ends the statement being formatted, when it is a call; its arguments get AL_ARG */
static u32 stmt_call_close = NONE;
/* tokens [a, b) are a plain value: a literal, or a name or path (a.b, m::C), after -, &, &mut or mut;
   a named argument's value after its name = */
static int plain_arg(u32 a, u32 b) {
	if (b - a > 2 && is_named_arg(a)) a += 2;
	if (a < b && (K(a) == T_MINUS || K(a) == T_AMP)) a++;
	if (a < b && K(a) == T_MUT) a++;
	if (b - a == 1 && (K(a) == T_INT || K(a) == T_FLOAT || K(a) == T_STR || K(a) == T_CHAR || K(a) == T_TRUE || K(a) == T_FALSE || K(a) == T_NONE)) return 1;
	for (u32 q = a; q < b; q++) {
		int name = K(q) == T_IDENT || K(q) == T_TIDENT;
		if ((q - a) % 2 == 0 ? !name : K(q) != T_DOT && K(q) != T_COLONCOLON) return 0;
	}
	return a < b && (b - a) % 2 == 1;
}
/* the arguments of the call whose ( is token open are plain values, but for the last: those are padded */
static int plain_args(u32 open) {
	u32 close = layout.v[open - base].value_end - 1;
	for (u32 from = open + 1; from < close;) {
		u32 end = arg_end(from);
		if (end <= from || end > close) return 0;
		if (end == close) break;
		if (!plain_arg(from, end)) return 0;
		from = end + 1;
	}
	return 1;
}
/* The parsed expression ends in a call's close, where its arguments may line up. */
static u32 last_call_close(u32 first) {
	u32 end = layout.v[first - base].end;
	return end > first && K(end - 1) == T_RPAREN ? end - 1 : NONE;
}

/* call arguments, [name =] expr */
static u32 f_args(void) {
	int whole = stmt_call_close != NONE && layout.v[P - base].value_end == stmt_call_close + 1 && plain_args(P);
	u32 ob = P;
	u32 open = eatk(T_LPAREN);
	u32 m = beg();
	while (!at(T_RPAREN)) {
		u32 k = beg();
		if (whole) put(ifbreak(NONE, txt("\x14")));
		if (is_named_arg(P)) { put(eat()); put(mark()); put(sp()); put(eat()); put(sp()); }
		put(f_expr());
		int c = comma_after();
		put(endc(k));
		if (!c) break;
	}
	return list_doc(ob, open, m, T_RPAREN, 1, 0, 0, 0);
}

/* [ items ]. Written as rows of several items, the rows stay, and columns of single literals
   line up (numbers to the right). Otherwise like any list. */
static VEC(u32) arr_ft, arr_nt;
static u32 f_array_items(u32 ob, u32 open) {
	u32 m = beg();
	u32 ft_base = arr_ft.n, nt_base = arr_nt.n;
	while (!at(T_RBRACK)) {
		u32 k = beg();
		u32 f = P;
		vpush(arr_ft, f);
		/* a blank line between items stays, and ends a run of lined-up items */
		if (arr_ft.n - ft_base > 1 && TI(P).gap_blank) put(hard());
		/* an item that is one call lines up its arguments like a call statement */
		u32 save = stmt_call_close;
		stmt_call_close = last_call_close(P);
		put(f_expr());
		stmt_call_close = save;
		int c = comma_after();
		vpush(arr_nt, P - f);
		put(endc(k));
		if (!c) break;
	}
	u32 *ftv = arr_ft.v + ft_base, *ntv = arr_nt.v + nt_base;
	u32 n = dstk.n - m;
	u32 rows = 0, maxrow = 0, run = 0;
	for (u32 i = 0; i < n; i++) {
		if (i == 0 || line_of(ftv[i]) != line_of(ftv[i - 1])) { rows++; run = 0; }
		if (++run > maxrow) maxrow = run;
	}
	if (rows < 2 || maxrow < 2) {
		arr_ft.n = ft_base; arr_nt.n = nt_base;
		return list_doc(ob, open, m, T_RBRACK, 1, 0, 0, 0);
	}
	if (!at(T_RBRACK)) fail();
	/* a table: single literals (or a negated one), no comments in them, line up in columns */
	int simple = 1;
	u32 *w = xcalloc(n * sizeof(u32));
	int *num = xcalloc(n * sizeof(int));
	for (u32 i = 0; i < n && simple; i++) {
		u32 f = ftv[i], c = ntv[i], toklen = c - (K(f + c - 1) == T_COMMA);
		int lit = K(f + toklen - 1);
		if (!(toklen == 1 || (toklen == 2 && K(f) == T_MINUS))) simple = 0;
		if (lit != T_INT && lit != T_FLOAT && lit != T_CHAR && lit != T_STR && lit != T_IDENT && lit != T_TRUE && lit != T_FALSE && lit != T_NONE) simple = 0;
		for (u32 t = f; t < f + c; t++) if (TI(t).nlead) simple = 0;
		if (!simple) break;
		for (u32 t = f; t < f + toklen; t++) {
			u32 o = toks.v[t].off, e = tok_end(t);
			for (u32 p = o; p < e; p++) if (((u8)S[p] & 0xc0) != 0x80) w[i]++;
		}
		num[i] = lit == T_INT || lit == T_FLOAT;
	}
	u32 colw[4096] = {0};
	if (simple) {
		u32 col = 0;
		for (u32 i = 0; i < n; i++) {
			if (i > 0 && line_of(ftv[i]) != line_of(ftv[i - 1])) col = 0;
			if (col < 4096 && w[i] > colw[col]) colw[col] = w[i];
			col++;
		}
	}
	u32 *it = xrealloc(NULL, n * sizeof(u32));
	memcpy(it, dstk.v + m, n * sizeof(u32));
	dstk.n = m;
	u32 k = beg();
	u32 col = 0;
	char pad[256];   /* a wider gap goes out in pieces: a string in a table has no length limit */
	memset(pad, ' ', sizeof pad);
	for (u32 i = 0; i < n; i++) {
		int newrow = i == 0 || line_of(ftv[i]) != line_of(ftv[i - 1]);
		if (newrow) { put(hard()); col = 0; }
		u32 cw = simple && col < 4096 ? colw[col] : 0;
		if (simple && num[i]) for (u32 gap = cw > w[i] ? cw - w[i] : 0; gap; ) { u32 piece = gap < sizeof pad ? gap : (u32)sizeof pad; put(txtn(pad, piece)); gap -= piece; }
		put(it[i]);
		put(txt(","));
		int lastinrow = i + 1 == n || line_of(ftv[i + 1]) != line_of(ftv[i]);
		if (!lastinrow) {
			if (simple && !num[i]) for (u32 gap = cw > w[i] ? cw - w[i] : 0; gap; ) { u32 piece = gap < sizeof pad ? gap : (u32)sizeof pad; put(txtn(pad, piece)); gap -= piece; }
			put(sp());
		}
		col++;
	}
	u32 ci = P++;
	put(lead_after(ci));
	u32 inner = endc(k);
	u32 ct = tok_text(ci), ctr = trail(ci);
	arr_ft.n = ft_base; arr_nt.n = nt_base;
	free(w); free(num); free(it);
	u32 in = indent(inner), h = hard();
	return CAT(open, in, h, ct, ctr);
}

/* { [params =>] statements }, as a block argument */
static u32 f_block_rest(u32 ob, u32 open, u32 head);
static u32 f_block_expr(void) {
	u32 ob = P;
	u32 open = eat();
	u32 q = P;
	while (K(q) == T_NL) q++;
	u32 head = NONE;
	if (role_at(ob) == LAYOUT_BLOCK_PARAMETERS) {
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
	return f_block_rest(ob, open, head);
}

static u32 f_primary(void) {
	u32 m = beg();
	switch (K(P)) {
	case T_INT: case T_FLOAT: case T_CHAR: case T_STR: case T_TRUE: case T_FALSE: case T_NONE:
		return eat();
	case T_STR_HEAD: {
		/* "a ${x} b": format expressions inside ${ }, or keep the literal verbatim if it cannot go on one line */
		u32 i = P, j = P, depth = 0;
		for (;; j++) {
			int k = K(j);
			if (k == T_STR_HEAD) depth++;
			else if (k == T_STR_TAIL && --depth == 0) break;
			else if (k == T_EOF) fail();
		}
		/* the expressions in ${ } are formatted, each on one line; with a comment or a line break inside, or an
		   expression that cannot go on one line (a block of statements), the literal stays as it is written */
		int plain = 1;
		for (u32 q = i; q <= j; q++) {
			if (K(q) == T_NL || (q > i && TI(q).nlead) || (q < j && TI(q).trail != NONE)) { plain = 0; break; }
		}
		if (plain) {
			u32 ndocs = docs.n, nkids = kids.n, npool = pool.n, nraws = raws.n;
			u32 save_close = stmt_call_close;
			u8 was_lead_used = TI(i).lead_used;
			stmt_call_close = NONE;
			u32 l = lead(i, 0);
			u32 k = beg();
			for (;;) {
				u32 piece = P++;
				put(tok_text(piece));
				if (K(piece) == T_STR_TAIL) break;
				put(txt("${"));
				u32 x = f_expr();
				if (hard_of(x) || (!at(T_STR_MID) && !at(T_STR_TAIL))) { plain = 0; break; }
				put(flat_group(x));
			}
			u32 body = endc(k);
			stmt_call_close = save_close;
			if (plain) return CAT(l, body, trail(j));
			docs.n = ndocs; kids.n = nkids; pool.n = npool; raws.n = nraws;
			TI(i).lead_used = was_lead_used;
		}
		u32 l = lead(i, 0), t = trail(j);
		u32 o = toks.v[i].off, e = tok_end(j);
		P = j + 1;
		return CAT(l, txtn(S + o, e - o), t);
	}
	case T_IDENT:
		put(eat());
		if (at(T_COLONCOLON)) {
			put(eat());
			if (at(T_TIDENT)) {
				int wa = 1;
				put(f_type_name(wa));
			} else put(eatk(T_IDENT));
		}
		return endc(m);
	case T_TIDENT: {
		int wa = 1;
		return f_type_name(wa);
	}
	case T_LPAREN:
		put(eat()); put(f_expr()); put(eatk(T_RPAREN));
		return endc(m);
	case T_LBRACK:
		if (role_at(P) == LAYOUT_FIXED_ARRAY) {
			put(f_type());
			if (at(T_LPAREN)) {
				put(eat());
				if (at(T_IDENT) && K(P + 1) == T_EQ) { put(eat()); put(sp()); put(eat()); put(sp()); }
				put(f_expr());
				put(eatk(T_RPAREN));
			} else if (at(T_LBRACK)) {
				u32 ob = P;
				u32 o = eat();
				put(f_array_items(ob, o));
			} else fail();
			return endc(m);
		}
		{ u32 ob = P; u32 o = eat(); return f_array_items(ob, o); }
	case T_LBRACE: return f_block_expr();
	case T_IF: return f_if(0);
	case T_STRUCT:
		put(eat()); put(f_args());
		return endc(m);
	case T_DIRECTIVE: {
		const char *d = dname();
		if (!strcmp(d, "#cast") || !strcmp(d, "#bitcast")) {
			put(eat()); put(eatk(T_LPAREN)); put(f_type()); put(eatk(T_COMMA)); put(sp()); put(f_expr()); put(eatk(T_RPAREN));
			return endc(m);
		}
		if (!strcmp(d, "#sizeof") || !strcmp(d, "#typeid") || !strcmp(d, "#enum_count")) { put(eat()); put(eatk(T_LPAREN)); put(f_type()); put(eatk(T_RPAREN)); return endc(m); }
		if (!strcmp(d, "#tag")) { put(eat()); put(eatk(T_LPAREN)); put(f_expr()); put(eatk(T_RPAREN)); return endc(m); }
		if (!strcmp(d, "#embed") || !strcmp(d, "#build")) { put(eat()); put(eatk(T_LPAREN)); put(eatk(T_STR)); put(eatk(T_RPAREN)); return endc(m); }
		if (!strcmp(d, "#caller_location") || !strcmp(d, "#debugger")) return eat();
		if (!strcmp(d, "#dump")) { put(eat()); put(sp()); put(f_expr()); return endc(m); }
		if (!strcmp(d, "#unsafe") || !strcmp(d, "#alloc")) { put(eat()); put(sp()); put(f_unary()); return endc(m); }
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
			if (role_at(P) == LAYOUT_TYPE_ARGUMENTS) put(f_type_list(T_RBRACK));
			if (at(T_LPAREN)) put(f_args());
			u32 seg = endc(m2);
			put(own_line ? indent(CAT(hard(), seg)) : seg);
		} else if (role_at(P) == LAYOUT_TYPE_ARGUMENTS) {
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
		if (at(T_MUT) || (role_at(P) == LAYOUT_MUTABILITY)) { put(eat()); put(sp()); }   /* &mut x, &m x */
		put(f_unary());
		return endc(m);
	case T_IDENT:
		if (role_at(P) == LAYOUT_MUTABILITY) { put(eat()); put(sp()); put(f_unary()); return endc(m); }   /* m x: a mutability parameter's mark */
		break;
	}
	return f_postfix();
}

static u32 orelse_at = NONE;   /* the first token of a statement's value: the orelse after it gets AL_ORELSE */

/* an operand with what hangs on it: orelse and as, which mix with no binary operator */
static u32 f_operand(void) {
	u32 m = beg();
	int mark = P == orelse_at;
	if (mark) orelse_at = NONE;
	put(f_unary());
	for (;;) {
		if (at(T_ORELSE)) {
			put(sp());
			if (mark) put(txt("\x15"));
			mark = 0;
			put(eat()); put(sp());
			if (at(T_IDENT) && K(P + 1) == T_LBRACE) { put(eat()); put(sp()); put(f_block()); }
			else if (at(T_LBRACE)) put(f_block());
			else if (form_at(P) >= 0) put(f_stmt());
			else put(f_unary());
			continue;
		}
		if (at(T_AS)) {   /* x as V; an if's as T.{ leaves the arms to f_if: . ends the expression */
			put(sp()); put(eat()); put(sp());
			if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { put(eat()); put(eat()); }
			put(f_type_name(0));
			continue;
		}
		return endc(m);
	}
}

/* The parser supplies each right operand's end. Consecutive operators of one tier
   share a layout group, with nested operands free to break on their own. Like a list, the group
   keeps the shape it was written in: a line break at any of its operators breaks it after each. */
static u32 chain_group(u32 lhs, u32 rest, int broken) {
	if (broken) return mkdoc(D_GROUP, CAT(lhs, indent(rest)), 3, hard_of(rest));
	/* no indentation: a broken list or block in an operand keeps the indentation of its line */
	return line_group(CAT(lhs, rest));
}
static int cmp_mark;   /* align a then-form condition that contains just one comparison */
static u32 f_binary_span(u32 stop) {
	int cm = cmp_mark;
	cmp_mark = 0;
	u32 mk = NONE;
	int more = 0;
	u32 lhs = f_operand();
	while (P < stop && role_at(P) == LAYOUT_INFIX) {
		int tier = binary_tier(K(P));
		u32 m = beg();
		int broken = 0;
		do {
			u32 rhs_end = layout.v[P - base].value_end;
			if (mk != NONE) more = 1;
			if (tier != 4) {
				put(sp());
				if (cm && tier == 3 && mk == NONE) put(mk = txt("\x05"));
			}
			u32 op = P;
			broken |= line_of(op) != end_line(op - 1) || line_of(op + 1) != end_line(op);
			put(eat());
			if (tier != 4) put(line());
			put(f_binary_span(rhs_end));
		} while (P < stop && role_at(P) == LAYOUT_INFIX && binary_tier(K(P)) == tier);
		u32 rest = endc(m);
		if (tier == 4) lhs = CAT(lhs, rest);
		/* Measure a comparison from the last line of its left operand, e.g. a call's closing ). */
		else if (tier == 3) lhs = CAT(lhs, chain_group(NONE, rest, broken));
		else lhs = chain_group(lhs, rest, broken);
	}
	if (mk != NONE && more) docs.v[mk].b = 0;
	return lhs;
}

static u32 f_expr(void) { return f_binary_span(NONE); }

/* ---- statements ---- */

/* The statements of a block whose { is token ob, already printed as open. One statement written
   on one line with its braces stays on one line when it fits; everything else is a statement a line. */
static int expand_block;   /* the next block is part of an if with an else, or an if body that acts: never on one line */
static int wide_block;     /* the next block is the body of a one-line function in a run: one line up to WIDTH_RUN */
static u32 f_block_rest(u32 ob, u32 open, u32 head) {
	int expand = expand_block, wide = wide_block;
	expand_block = 0; wide_block = 0;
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
		u32 all = CAT(open, hd, in, l2, close);
		return wide ? wide_group(all) : group(all);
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
static u32 f_block_x(int expand) {
	expand_block = expand;
	return f_block();
}

/* at a {: does an else follow its } ? */
/* the block at P does something other than leave: an if hides no action at the end of its line.
   { return x }, { break } and { continue } may stay beside the condition. */
static int acts_in_block(void) {
	u32 q = P + 1;
	while (K(q) == T_NL) q++;
	return K(q) != T_RETURN && K(q) != T_BREAK && K(q) != T_CONTINUE && K(q) != T_RBRACE;
}
static int else_after_block(void) {
	u32 q = layout.v[P - base].value_end;
	if (!q) return 0;
	while (K(q) == T_NL) q++;
	return K(q) == T_ELSE && K(q + 1) != T_FATARROW;
}

static u32 f_then_body(void) {
	if (at(T_LBRACE)) return f_block();
	if (form_at(P) >= 0) return f_stmt();
	return f_expr();
}

/* `else` may start the next line; else => is an arm of the match around the if */
static int else_ahead(void) {
	u32 q = P;
	while (K(q) == T_NL) q++;
	if (K(q) == T_ELSE && K(q + 1) != T_FATARROW) { P = q; return 1; }
	return 0;
}

/* if x as T.{ arms }: one arm a line, the `=>` of arms on consecutive lines lined up, even when they
   would fit on one line. values: the cases of if x == { 1, 2 => ... c'a'..=c'z' => ... else => ... } */
static u32 f_arms(int values) {
	u32 ob = P;
	u32 open = eatk(T_LBRACE);
	skipnl();
	u32 m = beg();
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
			for (;;) {
				if (!at(T_TIDENT)) fail();
				put(eat());
				if (!at(T_COMMA)) break;
				put(eat()); put(sp());
			}
		}
		if (!at(T_FATARROW)) fail();
		put(mark());
		put(sp()); put(eat()); put(sp());
		put(at(T_LBRACE) ? f_block() : f_stmt());
		comma_after();
		seps();
		put(endc(k));
		first = 0;
	}
	return list_doc(ob, open, m, T_RBRACE, 0, 1, 1, 1);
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
static int then_al;    /* the if being parsed is the value of a let or set: it lines up */
static u32 f_then_tail(u32 m, int chain) {
	int al = then_al;
	then_al = 0;
	u32 cond = endc(m);
	u32 t = beg();
	put(line());   /* a long arm breaks before then, so the condition is measured alone */
	if (al) put(txt("\x06"));
	put(eat()); put(sp());
	put(f_then_body());
	u32 arm = indent(endc(t));
	if (!else_ahead()) return group(CAT(cond, arm));
	u32 head = chain ? group(CAT(cond, arm)) : CAT(cond, arm);   /* the first then breaks with the elses */
	u32 k = beg();
	put(line());
	if (al) put(txt("\x07"));
	put(eat()); put(sp());
	if (at(T_IDENT) && K(P + 1) == T_LBRACE) { put(eat()); put(sp()); }   /* else e { }, the error bound */
	if (at(T_IF)) { in_else = 1; put(f_if(1)); } else put(f_then_body());
	u32 tail = endc(k);
	if (chain) return CAT(head, tail);
	u32 in = indent(tail);
	return group(CAT(head, in));
}

/* chain: inside a then-form else-if chain, whose `else`s all break together */
static int align_if;   /* the next f_if is the value of a let or set: its then form lines up */
static u32 f_if(int chain) {
	int after_else = in_else;
	in_else = 0;
	int al = align_if;
	align_if = 0;
	u32 m = beg();
	put(eatk(T_IF));
	put(sp());
	if (at(T_LET)) {
		put(eat()); put(sp());
		if (at(T_OWN)) { put(eat()); put(sp()); }   /* if let own k = x as V */
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT)); put(sp()); put(eatk(T_EQ)); put(sp());
		if (at(T_OWN)) { put(eat()); put(sp()); }
		put(f_expr());
		if (at(T_DOT) && K(P + 1) == T_LBRACE) { put(eat()); put(f_arms(0)); return endc(m); }   /* if let k = x as T.{ */
		if (at(T_THEN)) { then_al = al; return f_then_tail(m, chain); }
		put(sp());
		put(f_block_x(after_else || acts_in_block() || else_after_block()));
		if (else_ahead()) {
			put(sp()); put(eat()); put(sp());
			if (at(T_IDENT)) { put(eat()); put(sp()); }
			put(else_part());
		}
		return endc(m);
	}
	if (at(T_OWN) && K(P + 1) != T_LPAREN) { put(eat()); put(sp()); }
	else if (at(T_MUT) && K(P + 1) == T_IDENT) { put(eat()); put(sp()); }
	cmp_mark = al != 0;
	put(f_expr());
	if (role_at(P) == LAYOUT_VALUE_CASES) { put(sp()); put(eat()); put(sp()); put(f_arms(1)); return endc(m); }
	if (at(T_DOT) && K(P + 1) == T_LBRACE) { put(eat()); put(f_arms(0)); return endc(m); }   /* if x as T.{ */
	if (at(T_THEN)) { then_al = al; return f_then_tail(m, chain); }
	put(sp());
	put(f_block_x(after_else || acts_in_block() || else_after_block()));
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
static u32 f_use(void) {
	u32 m = beg();
	put(eat()); put(sp()); put(eatk(T_IDENT));
	while (at(T_COMMA)) { put(eat()); put(sp()); put(eatk(T_IDENT)); }
	return endc(m);
}

static u32 f_stmt(void) {
	u32 m = beg();
	u32 start = P;
	switch (form_at(start)) {
	case N_LET:
		put(eat()); put(sp());
		int discard = at(T_IDENT) && !strcmp(dname(), "_");
		if (at(T_MUT) || at(T_OWN)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		if (at(T_COLON)) { put(eat()); put(sp()); put(f_type()); }
		put(sp());
		if (!discard) put(txt("\x04"));   /* keep the explicit discard searchable as let _ = */
		put(eatk(T_EQ)); put(sp());
		if (at(T_IF)) align_if = 1;
		orelse_at = P;
		put(f_expr());
		return endc(m);
	case N_SET:
		if (at(T_DIRECTIVE)) { put(eat()); put(sp()); }
		put(eat()); put(sp());
		put(f_unary());
		put(sp()); put(txt("\x04")); put(eat()); put(sp());
		if (at(T_IF)) align_if = 1;
		orelse_at = P;
		put(f_expr());
		return endc(m);
	case N_IF: return f_if(0);
	case N_LOOP: case N_WHILE: case N_FOR:
		if (at(T_IDENT)) { put(eat()); put(eat()); put(sp()); }
		put(f_loopish()); return endc(m);
	case N_BREAK: case N_CONTINUE:
		put(eat());
		if (at(T_IDENT)) { put(sp()); put(eat()); }
		return endc(m);
	case N_RETURN:
		put(eat());
		if (P < layout.v[start - base].end) { put(sp()); orelse_at = P; put(f_expr()); }
		return endc(m);
	case N_BLOCK: return f_block();
	case N_USE: return f_use();
	case N_EXPRSTMT: break;
	default: fail();
	}
	u32 save = stmt_call_close;
	stmt_call_close = last_call_close(P);
	orelse_at = P;
	u32 r = f_expr();
	stmt_call_close = save;
	return r;
}

/* ---- declarations ---- */

/* the first token of a one-line function or type on t's line, or NONE */
static u32 one_line_decl_start(u32 t) {
	u32 ln = line_of(t);
	while (t > base && (line_of(t - 1) == ln || (K(t - 1) == T_NL && K(t) == T_RBRACE))) t--;
	int form = form_at(t);
	if (form != N_FN && form != N_STRUCT && form != N_ENUM && form != N_ERROR) return NONE;
	u32 end = layout.v[t - base].end;
	return end > t && K(end - 1) == T_RBRACE && line_of(end - 1) == ln ? t : NONE;
}
static int one_line_decl(u32 t) { return one_line_decl_start(t) != NONE; }
static u32 dwidth(const char *s, u32 n, int *nl);
/* the one-line function or type on token t's line is no wider than WIDTH_RUN and won't be forced
   onto multiple lines, so it stays on its line (avoiding run-1 vs run-2 idempotency drift). */
static int decl_stays(u32 t) {
	u32 first = one_line_decl_start(t);
	if (first == NONE) return 0;
	u32 end = layout.v[first - base].end;
	for (u32 i = first; i < end; i++) {
		if (K(i) == T_SEMI || K(i) == T_ELSE) return 0;
	}
	u32 from = toks.v[first].off;
	while (from > 0 && S[from - 1] != '\n') from--;
	int nl;
	return dwidth(S + from, tok_end(end - 1) - from, &nl) <= WIDTH_RUN;
}
/* first: the first token of a function or type. It is on one line, and so is one on the line above or below */
static int in_decl_run(u32 first) {
	if (!one_line_decl(first)) return 0;
	u32 ln = line_of(first);
	u32 up = first;
	while (up > base && (K(up - 1) == T_NL || line_of(up - 1) == ln)) up--;
	if (up > base && line_of(up - 1) + 1 == ln && !TI(first).nlead && decl_stays(up - 1)) return 1;
	u32 down = first;
	while (K(down) != T_EOF && (K(down) == T_NL || line_of(down) == ln)) down++;
	return K(down) != T_EOF && line_of(down) == ln + 1 && !TI(down).nlead && decl_stays(down);
}

static u32 f_decl(void) {
	u32 first = P;
	u32 m = beg();
	for (;;) {
		if (at(T_DIRECTIVE)) {
			const char *d = dname();
			if (!strcmp(d, "#unsafe") || !strcmp(d, "#alloc") || !strcmp(d, "#builtin") || !strcmp(d, "#decl") || !strcmp(d, "#packed")) { put(eat()); put(sp()); continue; }
			if (!strcmp(d, "#impl")) {
				put(eat()); put(eatk(T_LPAREN)); put(eatk(T_IDENT)); put(eatk(T_COLONCOLON)); put(eatk(T_IDENT)); put(eatk(T_RPAREN)); put(sp()); continue;
			}
			if (!strcmp(d, "#export")) {
				put(eat());
				if (at(T_LPAREN)) { put(eatk(T_LPAREN)); put(eatk(T_STR)); put(eatk(T_RPAREN)); }
				put(sp());
				continue;
			}
			if (!strcmp(d, "#link")) {
				put(eat()); put(eatk(T_LPAREN)); put(eatk(T_STR)); put(eatk(T_RPAREN)); put(ifbreak(txt("\x03"), NONE)); put(sp());
				continue;
			}
			if (!strcmp(d, "#library") || !strcmp(d, "#framework") || !strcmp(d, "#c_source") || !strcmp(d, "#js_source")) {
				/* no trailing comma here: the parser wants a key after every comma */
				put(eat());
				u32 ob = P;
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
				put(list_doc(ob, open, k, T_RPAREN, 0, 0, 0, 0));
				return endc(m);
			}
			fail();
		}
		if (at(T_PUB)) { put(eat()); put(sp()); continue; }
		break;
	}
	if (at(T_OWN) && (K(P + 1) == T_STRUCT || K(P + 1) == T_ENUM || K(P + 1) == T_ERROR)) { put(eat()); put(sp()); }
	switch (form_at(first)) {
	case N_FN:
		put(eat()); put(sp());
		if (at(T_TIDENT) && K(P + 1) == T_DOT) { put(eat()); put(eat()); }   /* fn Point.zero */
		if (at(T_TIDENT)) put(eat());   /* fn Point(...): the type's constructor */
		else put(eatk(T_IDENT));
		put(txt("\x12"));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		put(txt("\x10"));
		put(f_params());
		int ret = at(T_ARROW);
		if (ret) {
			put(sp()); put(txt("\x0f")); put(eat()); put(sp());
			/* the return type stays on one line, so a signature that is too wide breaks its parameters, not -> Array[ */
			u32 rt = f_type();
			put(hard_of(rt) ? rt : flat_group(rt));
		}
		if (at(T_LBRACE)) { put(sp()); if (ret) put(txt("\x11")); wide_block = in_decl_run(first); put(f_block()); }
		return endc(m);
	case N_STRUCT:
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		if (at(T_LBRACE)) { put(sp()); put(txt("\x16")); put(f_fields()); }
		return endc(m);
	case N_ENUM: {
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_LBRACK)) put(f_type_list(T_RBRACK));
		put(sp());
		put(txt("\x16"));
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
		put(list_doc(ob, open, k, T_RBRACE, 1, 1, force, 0));
		return endc(m);
	}
	case N_ERROR: case N_ERRSET:
		put(eat()); put(sp()); put(eatk(T_TIDENT));
		if (at(T_EQ)) {
			put(sp()); put(eat()); put(sp());
			for (;;) {
				if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { put(eat()); put(eat()); }
				put(f_type_name(0));
				if (!at(T_PIPE)) break;
				put(sp()); put(eat()); put(sp());
			}
		} else if (at(T_LBRACE)) { put(sp()); put(txt("\x16")); put(f_fields()); }
		return endc(m);
	case N_STATIC:
		put(eat()); put(sp());
		int discard = at(T_IDENT) && !strcmp(dname(), "_");
		if (at(T_MUT)) { put(eat()); put(sp()); }
		put(eatk(T_IDENT));
		if (at(T_COLON)) { put(eat()); put(sp()); put(f_type()); }
		if (!discard) put(txt("\x01"));   /* consecutive named globals line up their = */
		put(sp()); put(eatk(T_EQ)); put(sp());
		put(f_expr());
		return endc(m);
	case N_EXTERN:
		put(eat()); put(sp()); put(eatk(T_FN)); put(sp()); put(eatk(T_IDENT));
		put(txt("\x10"));
		put(f_params());
		if (at(T_ARROW)) {
			put(sp()); put(txt("\x0f")); put(eat()); put(sp());
			u32 rt = f_type();
			put(hard_of(rt) ? rt : flat_group(rt));
		}
		return endc(m);
	case N_USE: return f_use();
	case N_IMPORT:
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

typedef struct { u32 ind; u8 brk; u32 d; } Cmd;   /* brk: 0 flat, 1 broken, FREE flat with groups inside free to break */
#define FREE 2
static VEC(Cmd) cs, fq, suf;
static VEC(char) out;

/* columns of s[0..n), markers not counted; *nl: it holds a newline, the width is up to it */
static u32 dwidth(const char *s, u32 n, int *nl) {
	u32 w = 0;
	*nl = 0;
	for (u32 i = 0; i < n; i++) {
		u8 c = (u8)s[i];
		if (c == '\n') { *nl = 1; return w; }
		if (IS_MARK(c) || (c & 0xc0) == 0x80) continue;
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
		case D_RAW: { int nl; w -= (int)dwidth(pool.v + raws.v[d.a].at, raws.v[d.a].len, &nl); return w >= 0; }
		case D_CAT: for (u32 i = d.b; i-- > 0;) { Cmd x = {c.ind, c.brk, kids.v[d.a + i]}; vpush(fq, x); } break;
		case D_INDENT: { Cmd x = {c.ind, c.brk, d.a}; vpush(fq, x); break; }
		case D_GROUP: { Cmd x = {c.ind, (u8)(d.b == 2 ? 0 : d.b == 4 ? FREE : d.b == 3 || d.hard ? 1 : c.brk), d.a}; vpush(fq, x); break; }
		case D_LINE: if (c.brk == 1) return 1; w--; break;
		case D_SOFT: if (c.brk == 1) return 1; break;
		case D_HARD: return 1;
		case D_IFBREAK: { u32 x = c.brk == 1 ? d.a : d.b; if (x != NONE) { Cmd y = {c.ind, c.brk, x}; vpush(fq, y); } break; }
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
		case D_RAW: {
			/* every line after the first moves as far as the code line moved; blank lines stay empty */
			Raw r = raws.v[d.a];
			const char *s = pool.v + r.at;
			u32 ls = out.n, now = 0;
			while (ls > 0 && out.v[ls - 1] != '\n') ls--;
			while (ls + now < out.n && out.v[ls + now] == ' ') now++;
			u32 close = r.len - 3;
			while (s[close - 1] != '\n') close--;
			int delta = (int)now - (int)r.old;
			if (delta < -(int)(r.len - 3 - close)) delta = -(int)(r.len - 3 - close);   /* never into the text */
			u32 i = 0;
			while (s[i] != '\n') i++;
			emit(s, ++i);
			while (i < r.len) {
				u32 eol = i;
				while (eol < r.len && s[eol] != '\n') eol++;
				u32 b = i;
				while (b < eol && (s[b] == ' ' || s[b] == '\t')) b++;
				if (b == eol && eol < r.len) { emit("\n", 1); i = eol + 1; continue; }
				u32 from = i;
				if (delta < 0) from += (u32)-delta;
				for (int k = 0; k < delta; k++) emit(" ", 1);
				emit(s + from, eol - from + (eol < r.len));
				i = eol + 1;
			}
			int nl;
			pos = (u32)((int)dwidth(s + close, r.len - close, &nl) + delta);
			break;
		}
		case D_CAT: for (u32 i = d.b; i-- > 0;) { Cmd x = {c.ind, c.brk, kids.v[d.a + i]}; vpush(cs, x); } break;
		case D_INDENT: { Cmd x = {c.ind + IND, c.brk, d.a}; vpush(cs, x); break; }
		case D_GROUP: {
			Cmd x = {c.ind, 0, d.a};
			if (d.b == 2) x.brk = 0;
			else if (d.b == 4) x.brk = c.brk ? FREE : 0;
			else if (d.b == 3 || d.hard) x.brk = 1;
			else if (c.brk) x.brk = !fits(x, (int)(d.b ? WIDTH_RUN : WIDTH) - (int)pos);
			vpush(cs, x);
			break;
		}
		case D_LINE: case D_SOFT:
			if (c.brk != 1) { if (d.kind == D_LINE) { emit(" ", 1); pos++; } break; }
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
		case D_IFBREAK: { u32 x = c.brk == 1 ? d.a : d.b; if (x != NONE) { Cmd y = {c.ind, c.brk, x}; vpush(cs, y); } break; }
		case D_SUFFIX: { Cmd x = {c.ind, c.brk, d.a}; vpush(suf, x); break; }
		}
	}
	while (out.n && out.v[out.n - 1] == ' ') out.n--;
}

/* Lines up the text after marker mk on runs of lines. Alignment (gap 0): consecutive lines that
   all hold the marker, at one indentation; the text before it is padded. Comments (gap > 0):
   consecutive non-blank lines at one indentation, of which those with the marker line up, at
   least gap spaces after their trimmed code. AL_SET: only on lines that start with the let or set,
   and a run keeps to one operator (= lines up with =, += with +=) and one name column. AL_OP,
   AL_THEN, AL_ELSE: only on lets and sets whose value is a one-line if with an else; the condition's
   operators line up only when every line of the run has the same one. */
static int starts_assign(const char *s, u32 n) {
	return (n >= 4 && (!memcmp(s, "let ", 4) || !memcmp(s, "set ", 4))) || (n >= 12 && !memcmp(s, "#unsafe set ", 12));
}
/* where the name starts: a run keeps to one column, so let mut and let own do not line up with let */
static u32 name_col(u32 a) {
	const char *s = out.v + a;
	while (*s == ' ') s++;
	u32 n = *s == '#' ? 12 : 4;
	return n + (!memcmp(s + n, "mut ", 4) || !memcmp(s + n, "own ", 4) ? 4 : 0);
}
/* the words before fn on the line starting at a (#unsafe, pub, extern), a #link attribute skipped:
   one-line functions line up only with those that have the same */
static void fn_words(u32 a, const char **w, u32 *n) {
	const char *x = out.v + a, *e = out.v + out.n;
	while (x < e && *x == ' ') x++;
	if (e - x > 6 && !memcmp(x, "#link(", 6)) {
		while (x < e && *x != ')' && *x != '\n') x++;
		if (x < e && *x == ')') x++;
		while (x < e && *x == ' ') x++;
	}
	const char *y = x;
	while (y + 3 <= e && *y != '\n' && !(y[0] == 'f' && y[1] == 'n' && y[2] == ' ' && (y == x || y[-1] == ' '))) y++;
	*w = x; *n = (u32)(y - x);
}
static int same_fn_words(u32 a, u32 b) {
	const char *x, *y; u32 n, m;
	fn_words(a, &x, &n); fn_words(b, &y, &m);
	return n == m && !memcmp(x, y, n);
}
/* the words before struct, enum or error on the line starting at a (pub, own, #packed): one-line types line up only with
   those that have the same */
static void type_words(u32 a, const char **w, u32 *n) {
	const char *x = out.v + a, *e = out.v + out.n;
	while (x < e && *x == ' ') x++;
	const char *y = x;
	while (y < e && *y != '\n' && !((y == x || y[-1] == ' ')
		&& ((e - y > 7 && !memcmp(y, "struct ", 7)) || (e - y > 5 && !memcmp(y, "enum ", 5)) || (e - y > 6 && !memcmp(y, "error ", 6))))) y++;
	*w = x; *n = (u32)(y - x);
}
static int same_type_words(u32 a, u32 b) {
	const char *x, *y; u32 n, m;
	type_words(a, &x, &n); type_words(b, &y, &m);
	return n == m && !memcmp(x, y, n);
}
/* the operators right after the mk markers of the lines starting at a and b are the same */
static int same_op(char mk, u32 a, u32 b) {
	const char *x = memchr(out.v + a, mk, out.n - a), *y = memchr(out.v + b, mk, out.n - b);
	u32 n = 1;
	while (x[n] != ' ' && x[n] != '\n') n++;
	return !memcmp(x, y, n) && (y[n] == ' ' || y[n] == '\n');
}
/* the line from s (its text from k) to e holds a whole statement: not the tail of a broken one, not one that opens a block */
static int orelse_line(u32 s, u32 k, u32 e) {
	if (k < e && (out.v[k] == ')' || out.v[k] == ']' || out.v[k] == '}' || out.v[k] == '.')) return 0;
	char *c = memchr(out.v + s, CM, e - s);
	u32 z = c ? (u32)(c - out.v) : e;
	while (z > s && out.v[z - 1] == ' ') z--;
	return !(z > s && (out.v[z - 1] == '{' || out.v[z - 1] == '(' || out.v[z - 1] == '['));
}
static void align_pass(char mk, int gap) {
	if (!memchr(out.v, mk, out.n)) return;   /* nothing to line up: the pass would copy the text as it is */
	VEC(u32) ls = {0};
	vpush(ls, 0);
	for (u32 i = 0; i < out.n; i++) if (out.v[i] == '\n') vpush(ls, i + 1);
	u32 nl = ls.n;
	VEC(char) o = {0};
	u32 *pre = xcalloc((nl + 1) * sizeof(u32));    /* bytes before the marker, trimmed */
	u32 *wid = xcalloc((nl + 1) * sizeof(u32));    /* its columns */
	u32 *ind = xcalloc((nl + 1) * sizeof(u32));
	int *has = xcalloc((nl + 1) * sizeof(int));
	int *kind = xcalloc((nl + 1) * sizeof(int));   /* a line with a then: 2 a let or set; AL_PTYPE: 1 a default, 2 none */
	for (u32 l = 0; l < nl; l++) {
		u32 s = ls.v[l], e = l + 1 < nl ? ls.v[l + 1] - 1 : out.n;
		char *p = memchr(out.v + s, mk, e - s);
		u32 k = s;
		while (k < e && out.v[k] == ' ') k++;
		ind[l] = k - s;
		/* AL_ELSE is only on a let or set whose value is a then-form if with an else */
		if ((mk >= AL_OP && mk <= AL_ELSE) && memchr(out.v + s, AL_ELSE, e - s) && (mk == AL_ELSE || memchr(out.v + s, AL_THEN, e - s)))
			kind[l] = starts_assign(out.v + k, e - k) ? 2 : 0;
		if (mk == AL_PTYPE) kind[l] = memchr(out.v + s, AL_DEF, e - s) ? 1 : 2;   /* with a default, without */
		if (mk == AL_OP && kind[l] && !p) { has[l] = 1; continue; }   /* no comparison: the run's operators do not line up */
		if (!p || (mk == AL_SET && !starts_assign(out.v + k, e - k)) || ((mk >= AL_OP && mk <= AL_ELSE) && !kind[l])) continue;
		if ((mk == AL_PAREN || mk == AL_TLIST) && !memchr(out.v + s, AL_RET, e - s)) continue;   /* the ( lines up only with a -> */
		if (mk == AL_ORELSE && !orelse_line(s, k, e)) continue;
		if (mk == AL_RET || mk == AL_PAREN || mk == AL_BODY || mk == AL_TLIST || mk == AL_TYPE) {   /* one-line declarations only: a header that opens its body stays out */
			char *c = memchr(out.v + s, CM, e - s);
			u32 z = c ? (u32)(c - out.v) : e;
			while (z > s && out.v[z - 1] == ' ') z--;
			if (z > s && out.v[z - 1] == '{') continue;
		}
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
		/* lets split where their = does */
		if (!gap) while (r < nl && has[r] && ind[r] == ind[l] && kind[r] == kind[l]
				&& (mk != AL_SET || (same_op(mk, ls.v[r], ls.v[l]) && name_col(ls.v[r]) == name_col(ls.v[l])))
				&& (kind[l] != 2 || name_col(ls.v[r]) == name_col(ls.v[l]))
				&& ((mk != AL_TLIST && mk != AL_PAREN && mk != AL_RET && mk != AL_BODY) || same_fn_words(ls.v[r], ls.v[l]))
				&& (mk != AL_TYPE || same_type_words(ls.v[r], ls.v[l]))) r++;
		else {
			for (u32 x = l + 1; x < nl; x++) {
				u32 xs = ls.v[x], xe = x + 1 < nl ? ls.v[x + 1] - 1 : out.n;
				if (xe == xs || ind[x] != ind[l]) break;
				if (has[x]) r = x + 1;
			}
		}
		u32 col = 0;
		for (u32 x = l; x < r; x++) if (has[x] && wid[x] > col) col = wid[x];
		/* the widest lines stay where they are while they stick out past the others */
		while (!gap) {
			u32 next = 0;
			for (u32 x = l; x < r; x++) if (has[x] && wid[x] < col && wid[x] > next) next = wid[x];
			if (!next || col - next <= OUTLIER) break;
			col = next;
		}
		col += (u32)gap;
		int skip = 0;   /* AL_OP: a line without a comparison, or with another one */
		for (u32 x = l; mk == AL_OP && !skip && x < r; x++) {
			u32 xs = ls.v[x], xe = x + 1 < nl ? ls.v[x + 1] - 1 : out.n;
			if (!memchr(out.v + xs, mk, xe - xs) || !same_op(mk, xs, ls.v[l])) skip = 1;
		}
		for (u32 x = l; x < r; x++) {
			u32 xs = ls.v[x], xe = x + 1 < nl ? ls.v[x + 1] - 1 : out.n;
			if (!has[x] || skip) {
				for (u32 i = xs; i < xe; i++) vpush(o, out.v[i]);
				if (x + 1 < nl) vpush(o, '\n');
				continue;
			}
			for (u32 i = xs; i < xs + pre[x]; i++) vpush(o, out.v[i]);
			int nl_dummy;
			char *cm = memchr(out.v + xs, CM, xe - xs);
			u32 code = cm ? (u32)(cm - out.v) - xs : xe - xs;
			while (code && out.v[xs + code - 1] == ' ') code--;
			/* a line that fits stays where it is when lining it up would pass WIDTH; one-line functions and types in a run have WIDTH_RUN */
			u32 room = mk == AL_RET || mk == AL_PAREN || mk == AL_BODY || mk == AL_TLIST || mk == AL_TYPE ? WIDTH_RUN : WIDTH;
			u32 width = dwidth(out.v + xs, code, &nl_dummy);
			int fits_room = gap || col <= wid[x] || width > room || width + col - wid[x] <= room;
			if (fits_room) for (u32 i = wid[x]; i < col; i++) vpush(o, ' ');
			char *p = memchr(out.v + xs, mk, xe - xs);
			for (u32 i = (u32)(p - out.v) + 1; i < xe; i++) {
				/* a then-form let that stays where it is leaves the later runs of its operator, then and else too */
				if (!fits_room && mk >= AL_SET && mk <= AL_THEN && out.v[i] > mk && out.v[i] <= AL_ELSE) continue;
				vpush(o, out.v[i]);
			}
			if (x + 1 < nl) vpush(o, '\n');
		}
		l = r;
	}
	free(out.v);
	out.v = o.v; out.n = o.n; out.cap = o.cap;
	free(ls.v); free(pre); free(wid); free(ind); free(has); free(kind);
}

/* Lines up the arguments of runs of one-line calls (AL_ARG). A run: three or more consecutive lines,
   each one call (a statement or an array item) to the same callee at one indentation, with as many arguments, named alike, all but
   the last plain values (plain_args). Each
   argument starts at one column; a column of numbers lines up to the right. A line with an argument
   OUTLIER wider than the rest of its column leaves the run and splits it; a run that would pass WIDTH
   stays as it is. */
#define ARGS_MAX 32
typedef struct {
	u32 s, e;               /* the line; e at its newline */
	u32 code;               /* where its code ends: before a trailing comment */
	u32 n;                  /* arguments, 0 when the line is no call of a run */
	u32 at[ARGS_MAX];       /* the marker before each */
	u32 pad[ARGS_MAX];      /* spaces after it, or before it in a column of numbers */
	u8 right[ARGS_MAX];     /* a column of numbers */
	u8 aligned;
} ArgLine;
/* argument c of line x: its bytes, without the ", " after it */
static void arg_span(const ArgLine *x, u32 c, u32 *a, u32 *b) {
	*a = x->at[c] + 1;
	*b = c + 1 < x->n ? x->at[c + 1] - 2 : x->code - 1;
}
static u32 arg_width(const ArgLine *x, u32 c) {
	u32 a, b; int nl;
	arg_span(x, c, &a, &b);
	return dwidth(out.v + a, b - a, &nl);
}
/* the length of a named argument's name, name = value; 0 for a positional one */
static u32 arg_name(const ArgLine *x, u32 c) {
	u32 a, b;
	arg_span(x, c, &a, &b);
	u32 i = a;
	while (i < b && identc(out.v[i])) i++;
	return i > a && i + 3 <= b && !memcmp(out.v + i, " = ", 3) ? i - a : 0;
}
static int arg_number(const ArgLine *x, u32 c) {
	u32 a, b;
	arg_span(x, c, &a, &b);
	if (a < b && out.v[a] == '-') a++;
	if (a == b || out.v[a] < '0' || out.v[a] > '9') return 0;
	for (; a < b; a++) if (!identc(out.v[a]) && out.v[a] != '.') return 0;
	return 1;
}
/* the same callee at the same indentation, as many arguments, named alike */
static int same_call(const ArgLine *x, const ArgLine *y) {
	u32 px = x->at[0] - x->s, py = y->at[0] - y->s;
	if (x->n != y->n || px != py || memcmp(out.v + x->s, out.v + y->s, px)) return 0;
	for (u32 c = 0; c < x->n; c++) {
		u32 nx = arg_name(x, c), ny = arg_name(y, c);
		if (nx != ny || memcmp(out.v + x->at[c] + 1, out.v + y->at[c] + 1, nx)) return 0;
	}
	return 1;
}
static void align_run(ArgLine *run, u32 n) {
	if (n < 3) return;
	u32 cols = run[0].n;
	u32 widest[ARGS_MAX] = {0};
	u8 right[ARGS_MAX];
	for (u32 c = 0; c < cols; c++) {
		right[c] = 1;
		for (u32 i = 0; i < n; i++) {
			u32 w = arg_width(&run[i], c);
			if (w > widest[c]) widest[c] = w;
			if (!arg_number(&run[i], c)) right[c] = 0;
		}
	}
	/* the columns that pad: all but the last, unless it is numbers */
	u32 padded = cols - !right[cols - 1];
	/* lines OUTLIER wider than the rest of a column leave the run; the pieces between them are runs */
	u8 *out_of = xcalloc(n);
	int any = 0;
	for (u32 c = 0; c < padded; c++) {
		u32 next = 0;
		for (u32 i = 0; i < n; i++) { u32 w = arg_width(&run[i], c); if (w < widest[c] && w > next) next = w; }
		if (!next || widest[c] - next <= OUTLIER) continue;
		for (u32 i = 0; i < n; i++) if (arg_width(&run[i], c) == widest[c]) { out_of[i] = 1; any = 1; }
	}
	if (any) {
		for (u32 i = 0; i < n;) {
			u32 j = i;
			while (j < n && !out_of[j]) j++;
			align_run(run + i, j - i);
			i = j + 1;
		}
		free(out_of);
		return;
	}
	free(out_of);
	for (u32 i = 0; i < n; i++) {
		int nl;
		u32 w = dwidth(out.v + run[i].s, run[i].code - run[i].s, &nl);
		for (u32 c = 0; c < padded; c++) w += widest[c] - arg_width(&run[i], c);
		if (w > WIDTH) return;
	}
	for (u32 i = 0; i < n; i++) {
		run[i].aligned = 1;
		for (u32 c = 0; c < padded; c++) { run[i].pad[c] = widest[c] - arg_width(&run[i], c); run[i].right[c] = right[c]; }
	}
}
static void align_args(void) {
	VEC(ArgLine) ls = {0};
	for (u32 s = 0; s <= out.n;) {
		u32 e = s;
		while (e < out.n && out.v[e] != '\n') e++;
		ArgLine x;
		memset(&x, 0, sizeof x);
		x.s = s; x.e = e; x.code = e;
		char *cm = memchr(out.v + s, CM, e - s);
		if (cm) x.code = (u32)(cm - out.v);
		while (x.code > s && out.v[x.code - 1] == ' ') x.code--;
		/* an array item: the comma after its ) is not part of the call */
		if (x.code > s + 1 && out.v[x.code - 1] == ',' && out.v[x.code - 2] == ')') x.code--;
		u32 marks = 0;
		for (u32 i = s; i < x.code; i++) if (out.v[i] == AL_ARG) { if (marks < ARGS_MAX) x.at[marks] = i; marks++; }
		/* the whole call is on the line: it ends with its ) */
		if (marks && marks <= ARGS_MAX && out.v[x.code - 1] == ')') x.n = marks;
		vpush(ls, x);
		s = e + 1;
	}
	for (u32 l = 0; l < ls.n;) {
		u32 r = l + 1;
		if (ls.v[l].n) while (r < ls.n && ls.v[r].n && same_call(&ls.v[r], &ls.v[l])) r++;
		if (ls.v[l].n) align_run(ls.v + l, r - l);
		l = r;
	}
	VEC(char) o = {0};
	for (u32 l = 0; l < ls.n; l++) {
		ArgLine *x = &ls.v[l];
		if (!x->aligned) for (u32 i = x->s; i < x->e; i++) vpush(o, out.v[i]);
		else {
			for (u32 i = x->s; i < x->at[0]; i++) vpush(o, out.v[i]);
			for (u32 c = 0; c < x->n; c++) {
				u32 a = x->at[c] + 1, b = c + 1 < x->n ? x->at[c + 1] : x->e;
				if (x->right[c]) for (u32 i = 0; i < x->pad[c]; i++) vpush(o, ' ');
				for (u32 i = a; i < b; i++) vpush(o, out.v[i]);
				if (!x->right[c]) for (u32 i = 0; i < x->pad[c]; i++) vpush(o, ' ');
			}
		}
		if (l + 1 < ls.n) vpush(o, '\n');
	}
	free(out.v);
	out.v = o.v; out.n = o.n; out.cap = o.cap;
	free(ls.v);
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
			/* after } a newline only parts arms (A => { } B => { }), which may share a line: statements may not */
			if (pk == T_NL || pk == T_LPAREN || pk == T_LBRACK || pk == T_LBRACE || pk == T_RBRACE) continue;
		}
		/* a newline before else is no separator: the parser looks past it. Nor before a type name,
		   which continues no expression: variants (enum { A B }) and arms may go without one */
		if ((k == T_RPAREN || k == T_RBRACK || k == T_RBRACE || k == T_EOF || k == T_ELSE || k == T_TIDENT) && v->n && v->v[v->n - 1].k == T_NL) v->n--;
		NTok t = {k, md->src + toks.v[i].off, k == T_NL ? 0 : tok_end(i) - toks.v[i].off};
		/* a raw string compares by its value: fmt moves the lines of one whose closing """ is indented */
		if (k == T_STR && t.n >= 6 && t.s[1] == '"' && t.s[2] == '"') { t.s = str_of(tok_val.v[i]); t.n = str_len(tok_val.v[i]); }
		vpush(*v, t);
	}
}

static u32 add_module(const char *path, char *src, u32 len, int record_layout) {
	int save_no_embed = parse_no_embed;
	parse_no_embed = 1;
	Module m = {0};
	m.src = src;
	m.src_len = len;
	m.path = xstrdup(path);
	m.name = intern_c("fmt");
	m.unit = mods.n;
	m.quiet_lints = 1;
	vpush(mods, m);
	u32 mi = mods.n - 1;
	lex_module(mi);
	if (record_layout) {
		layout.n = 0;
		u32 count = mods.v[mi].tok_end - mods.v[mi].tok_first;
		vgrow(layout, count);
		memset(layout.v, 0, count * sizeof(*layout.v));
		mods.v[mi].layout = layout.v;
	}
	if (!n_errors) parse_module(mi);
	mods.v[mi].layout = NULL;
	parse_no_embed = save_no_embed;
	return mi;
}

/* ---- then arms that run over lines become blocks ----
   The formatted text is parsed again with every then-form if noted (then_spans). An if / else if
   chain that is not on one line is rewritten in blocks: then becomes {, a } closes each
   arm, and the text is formatted once more. */

typedef struct { u32 at, cut; const char *text; } Edit;   /* replace cut bytes at at with text */
static int then_depth;
static int edit_cmp(const void *a, const void *b) {
	u32 x = ((const Edit *)a)->at, y = ((const Edit *)b)->at;
	return x < y ? 1 : x > y ? -1 : 0;   /* last first, so earlier offsets stay good */
}
/* where a } closing an arm ending at token e goes: after e, or after a comment that ends its line */
static u32 arm_close(const Module *md, u32 e) {
	u32 o = tok_end(e), q = o;
	while (q < md->src_len && md->src[q] == ' ') q++;
	if (q + 1 < md->src_len && md->src[q] == '/' && md->src[q + 1] == '/') { while (q < md->src_len && md->src[q] != '\n') q++; return q; }
	return o;
}
static int arm_lines(const Module *md, u32 first, u32 last) {
	u32 a = toks.v[first].off, b = tok_end(last);
	return memchr(md->src + a, '\n', b - a) != NULL;
}
/* the then-form if starting at token t, or NONE */
static u32 span_at(u32 t) {
	for (u32 i = 0; i < then_spans.n; i++) if (then_spans.v[i].if_tok == t) return i;
	return NONE;
}
static int then_blocks(u32 mo, char **res, u32 *res_len) {
	const Module *md = &mods.v[mo];
	u32 n = then_spans.n;
	if (!n) return 0;
	u32 *up = xrealloc(NULL, n * sizeof(u32));   /* the if whose else this one is, in a chain */
	u8 *conv = xrealloc(NULL, n);
	for (u32 i = 0; i < n; i++) { up[i] = NONE; conv[i] = 0; }
	for (u32 i = 0; i < n; i++) {
		ThenSpan s = then_spans.v[i];
		if (s.else_tok != NONE && K(s.else_tok + 1) == T_IF) { u32 c = span_at(s.else_tok + 1); if (c != NONE) up[c] = i; }
	}
	int any = 0;
	for (u32 i = 0; i < n; i++) {
		ThenSpan s = then_spans.v[i];
		u32 eb = s.else_tok == NONE ? NONE : s.else_tok + 1;
		/* the if over more than one line, its condition included: then breaking before then or else */
		int over = arm_lines(md, s.if_tok, s.then_end) || (eb != NONE && K(eb) != T_IF && arm_lines(md, s.if_tok, s.else_end));
		if (!over) continue;
		u32 r = i;
		while (up[r] != NONE) r = up[r];
		conv[r] = 1;
	}
	for (u32 i = 0; i < n; i++) {   /* then { with a comment before it: the chain stays as it is */
		ThenSpan s = then_spans.v[i];
		u32 a = tok_end(s.then_tok - 1), b = toks.v[s.then_tok].off;
		if (K(s.then_tok + 1) != T_LBRACE || !memchr(md->src + a, '/', b - a)) continue;
		u32 r = i;
		while (up[r] != NONE) r = up[r];
		conv[r] = 2;
	}
	for (u32 i = 0; i < n; i++) if (conv[i] == 1) any = 1;
	if (!any) { free(up); free(conv); return 0; }
	VEC(Edit) ed = {0};
	for (u32 i = 0; i < n; i++) {
		u32 r = i;
		while (up[r] != NONE) r = up[r];
		if (conv[r] != 1) continue;
		ThenSpan s = then_spans.v[i];
		/* the { goes on the condition's line, before a comment there */
		u32 at = tok_end(s.then_tok - 1), to = toks.v[s.then_tok].off, end = tok_end(s.then_tok);
		int com = memchr(md->src + at, '/', to - at) != NULL;
		if (K(s.then_tok + 1) == T_LBRACE) { Edit o = {at, end - at, " "}; vpush(ed, o); }
		else if (com) {
			Edit o = {at, 0, " {"}, d = {to, end - to, ""};
			vpush(ed, o); vpush(ed, d);
		} else { Edit o = {at, end - at, " {\n"}; vpush(ed, o); }
		if (K(s.then_tok + 1) != T_LBRACE) { Edit c = {arm_close(md, s.then_end), 0, "\n}"}; vpush(ed, c); }
		if (s.else_tok == NONE) continue;
		u32 eb = s.else_tok + 1;
		if (K(eb) == T_IF || K(eb) == T_LBRACE || (K(eb) == T_IDENT && K(eb + 1) == T_LBRACE)) continue;
		Edit e = {tok_end(s.else_tok), 0, " {\n"}, c = {arm_close(md, s.else_end), 0, "\n}"};
		vpush(ed, e); vpush(ed, c);
	}
	free(up); free(conv);
	qsort(ed.v, ed.n, sizeof(Edit), edit_cmp);
	VEC(char) b = {0};
	u32 from = md->src_len;
	VEC(char) tail = {0};   /* built back to front, reversed at the end */
	for (u32 i = 0; i < ed.n; i++) {
		Edit e = ed.v[i];
		for (u32 k = from; k-- > e.at + e.cut;) vpush(tail, md->src[k]);
		for (u32 k = (u32)strlen(e.text); k-- > 0;) vpush(tail, e.text[k]);
		from = e.at;
	}
	for (u32 k = from; k-- > 0;) vpush(tail, md->src[k]);
	for (u32 k = tail.n; k-- > 0;) vpush(b, tail.v[k]);
	vpush(b, 0);
	free(tail.v); free(ed.v);
	*res = b.v;
	*res_len = b.n - 1;
	return 1;
}

/* formats src; 0 and the result in *res, or 1 after printing why not. quiet: 2 for a file that
   does not parse, without its errors. A directory checks silently before reporting warnings on
   valid files. A buffer or internal rewrite is silent on both passes. */
enum { FMT_EXPLICIT, FMT_DIRECTORY, FMT_SILENT };
static int fmt_source_raw(const char *path, char *src, u32 len, char **res, u32 *res_len, int quiet) {
	/* a file before this one may have stopped in fail(), with any of these set */
	cmp_mark = expand_block = wide_block = in_else = then_al = align_if = 0;
	stmt_call_close = orelse_at = NONE;
	n_errors = 0;
	int errs = 0;
	errors_quiet = quiet;
	u32 mi = add_module(path, src, len, 1);
	errors_quiet = 0;
	if (n_errors > errs) { if (!quiet) return 1; n_errors = 0; return 2; }
	Module *md = &mods.v[mi];
	S = md->src; SN = md->src_len;
	scan_comments(S, SN, md->tok_first, md->tok_end);
	static VEC(char) in_coms;
	in_coms.n = 0;
	for (u32 i = 0; i < cpool.n; i++) vpush(in_coms, cpool.v[i]);
	u32 in_ncoms = coms.n;
	docs.n = 0; kids.n = 0; dstk.n = 0; pool.n = 0; raws.n = 0;
	arr_ft.n = 0; arr_nt.n = 0;
	stmt_call_close = NONE;
	/* set for the next list, block or if and taken there: a format that failed in between left them set */
	orelse_at = NONE; cmp_mark = 0; expand_block = 0; wide_block = 0; in_else = 0; then_al = 0; align_if = 0;
	if (setjmp(fail_jmp)) {
		u32 l, c;
		tok_pos(fail_tok, &l, &c);
		fprintf(stderr, "%s:%u:%u: pomar fmt cannot format this (%s); the file is left as it is\n", path, l, c, tok_name(K(fail_tok)));
		arr_ft.n = 0; arr_nt.n = 0;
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
	align_pass(AL_PTYPE, 0);
	align_pass(AL_DEF, 0);
	align_pass(AL_LINK, 0);
	align_pass(AL_TLIST, 0);
	align_pass(AL_PAREN, 0);
	align_pass(AL_RET, 0);
	align_pass(AL_BODY, 0);
	align_pass(AL_TYPE, 0);
	align_pass(AL_SET, 0);
	align_pass(AL_OP, 0);
	align_pass(AL_THEN, 0);
	align_pass(AL_ELSE, 0);
	align_args();
	align_pass(AL_ORELSE, 0);
	align_pass(CM, CGAP);
	{	/* a marker the passes did not use (a second one on a line) */
		u32 o = 0;
		for (u32 i = 0; i < out.n; i++) if (!IS_MARK(out.v[i])) out.v[o++] = out.v[i];
		out.n = o;
	}
	/* the check: the result parses, with the same tokens and comments */
	char *r = xrealloc(NULL, out.n + 1);
	memcpy(r, out.v, out.n);
	r[out.n] = 0;
	u32 rn = out.n;
	then_spans.n = 0;
	parse_then_spans = 1;
	errors_quiet = quiet != FMT_DIRECTORY;
	u32 mo = add_module(path, r, rn, 0);
	errors_quiet = 0;
	parse_then_spans = 0;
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
		if (coms.n != in_ncoms || cpool.n != in_coms.n || (cpool.n && memcmp(cpool.v, in_coms.v, cpool.n))) bad = 3;
	}
	free(a.v); free(b.v);
	if (bad) {
		fprintf(stderr, "%s: pomar fmt made a mistake (%s); the file is left as it is\n", path,
			bad == 1 ? "the result does not parse" : bad == 2 ? "the tokens changed" : "the comments changed");
		return 1;
	}
	char *blocks; u32 bn;
	if (then_blocks(mo, &blocks, &bn)) {
		if (++then_depth > 2) {
			fprintf(stderr, "%s: pomar fmt made a mistake (a then arm keeps running over lines); the file is left as it is\n", path);
			free(blocks);
			then_depth = 0; return 1;
		}
		int q = fmt_source_raw(path, blocks, bn, res, res_len, FMT_SILENT);
		then_depth = 0;
		if (q == 2 && getenv("POMAR_FMT_DEBUG")) fprintf(stderr, "%.*s", (int)bn, blocks);
		if (q == 2) { fprintf(stderr, "%s: pomar fmt made a mistake (the arms put in blocks do not parse); the file is left as it is\n", path); return 1; }
		return q;
	}
	*res = r;
	*res_len = rn;
	return 0;
}

/* The marker bytes are control bytes, and a string or a comment may hold one. Such a file is formatted with each
   marker byte it holds swapped for an unused byte (UTF-8-invalid bytes first, then control bytes), and swapped back. */
static int fmt_source(const char *path, char *src, u32 len, char **res, u32 *res_len, int quiet) {
	static const unsigned char spare[] = {
		0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff, 0xc0, 0xc1,
		0x08, 0x0b, 0x0c, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x7f, 0
	};
	u8 held[256] = {0}, to[256], back[256];
	int marks = 0;
	for (u32 i = 0; i < len; i++) { held[(u8)src[i]] = 1; if (IS_MARK(src[i])) marks = 1; }
	if (!marks) return fmt_source_raw(path, src, len, res, res_len, quiet);
	for (int c = 0; c < 256; c++) to[c] = back[c] = (u8)c;
	u32 next = 0;
	for (int c = 1; c < 0x20; c++) {
		if (!IS_MARK(c) || !held[c]) continue;
		while (spare[next] && held[(u8)spare[next]]) next++;
		if (!spare[next]) return fmt_source_raw(path, src, len, res, res_len, quiet);   /* none left: the check refuses the file */
		to[c] = (u8)spare[next]; back[to[c]] = (u8)c;
		next++;
	}
	for (u32 i = 0; i < len; i++) src[i] = (char)to[(u8)src[i]];
	*res = NULL;
	int r = fmt_source_raw(path, src, len, res, res_len, quiet);
	for (u32 i = 0; i < len; i++) src[i] = (char)back[(u8)src[i]];
	if (!r && *res && *res != src) for (u32 i = 0; i < *res_len; i++) (*res)[i] = (char)back[(u8)(*res)[i]];
	return r;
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
	snprintf(tmp, sizeof tmp, "%s.%d.fmt-tmp", path, pmr_pid());   /* the pid: two pomar fmt runs on one file do not share it */
	FILE *o = fopen(tmp, "wb");
	int ok = o != NULL && fwrite(res, 1, rn, o) == rn;
	if (o && fclose(o) != 0) ok = 0;
	if (!ok || pmr_replace_file(tmp, path) != 0) {
		fprintf(stderr, "pomar fmt: cannot write %s\n", path);
		remove(tmp);
		n_failed++;
	}
}

/* every .pmr file under dir, in name order; the folders skip_walk_dir names are skipped */
static void fmt_dir(const char *dir) {
	StrList names = {0};
	if (!dir_names(dir, &names)) { fprintf(stderr, "pomar fmt: cannot read %s\n", dir); n_failed++; return; }
	size_t dl = strlen(dir);
	while (dl > 1 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\')) dl--;
	for (u32 i = 0; i < names.n; i++) {
		char p[8192];
		snprintf(p, sizeof p, "%.*s/%s", (int)dl, dir, names.v[i]);
		struct stat st;
		if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) { if (!skip_walk_dir(names.v[i])) fmt_dir(p); }
		else if (is_pmr_name(names.v[i])) fmt_path(p, 1);
		free(names.v[i]);
	}
	free(names.v);
}

/* The library (pomarc.c): src formatted into *res, 0; 1 when it does not parse or cannot be formatted.
   What it lexes and parses is taken back off, so a loaded program stays as it was. */
int fmt_text(const char *src, u32 len, char **res, u32 *res_len) {
	u32 ntoks = toks.n, nvals = tok_val.n, nnums = nums.n, nmods = mods.n, nerr = n_errors, ndiag = diags.n, nn, ne, ng;
	parse_marks(&nn, &ne, &ng);
	int collect = diag_collect, pu = parsed_use, save_no_embed = parse_no_embed, save_then_spans = parse_then_spans;
	diag_collect = 0;
	char *copy = xrealloc(NULL, (size_t)len + 1); memcpy(copy, src, len); copy[len] = 0;
	*res = NULL;
	/* a buffer with too many errors or OOM ends the format, not the editor's process */
	jmp_buf jb, *bail = diag_bail, *old_oom = xoom_bail;
	int r;
	diag_bail = &jb;
	xoom_bail = &jb;
	if (setjmp(jb)) { r = 2; then_depth = 0; } else r = fmt_source("<buffer>", copy, len, res, res_len, FMT_SILENT);
	diag_bail = bail; xoom_bail = old_oom; errors_quiet = 0;
	parse_no_embed = save_no_embed;
	parse_then_spans = save_then_spans;
	for (u32 i = nmods; i < mods.n; i++) {
		if (mods.v[i].src != *res) free(mods.v[i].src);
		free(mods.v[i].path); free(mods.v[i].line_start);
	}
	mods.n = nmods; toks.n = ntoks; tok_val.n = nvals; nums.n = nnums;
	parse_truncate(nn, ne, ng);
	parsed_use = pu;
	diag_truncate(ndiag);
	n_errors = nerr; diag_collect = collect;
	if (r && *res) { free(*res); *res = NULL; }
	return r != 0;
}

int fmt_main(int argc, char **argv) {
	int use_stdin = 0, npaths = 0;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) check_only = 1;
		else if (!strcmp(argv[i], "--stdin")) use_stdin = 1;
		else if (argv[i][0] == '-') {
			int asked = !strcmp(argv[i], "--help") || !strcmp(argv[i], "-h");
			fprintf(asked ? stdout : stderr, "usage: pomar fmt [--check] [file.pmr|dir ...]   rewrite the files in place (default: .)\n"
				"       pomar fmt --stdin                        format standard input to standard output\n");
			return asked ? 0 : 2;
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
