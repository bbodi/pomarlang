/* Hand-written recursive descent parser. One token of lookahead except where noted.
 * Produces flat nodes; children are appended before their parent. */
#include <assert.h>
#include "ast.h"

VecNode nodes;
VecU32 extra;

static u32 P;          /* current token */
static u32 mod_id;
int parse_lazy_std;            /* a std function's body is skipped: the checker parses it when the function is first used */
static int saw_block_type;     /* a #block type was parsed since the fn's parameters began: its body is needed early */

#define K(i) (toks.v[i].kind)
static int cur(void) { return K(P); }
static int at(int k) { return K(P) == k; }
static u32 adv(void) { u32 t = P; if (K(P) != T_EOF) P++; return t; }
static int accept(int k) { if (at(k)) { adv(); return 1; } return 0; }
static u32 expect(int k, const char *what) {
	if (!at(k)) {
		error_at(P, "expected %s, found %s", what ? what : tok_name(k), tok_name(cur()));
		return P;
	}
	return adv();
}
/* a value name; a capital here is the common mistake of naming a constant like a type */
static u32 expect_value_name(void) {
	if (at(T_TIDENT)) {
		const char *n = str_of(TOKSTR(P));
		error_at(P, "%s names a type; a value name is snake_case, or two or more capital letters for a constant", n);
		return adv();
	}
	return expect(T_IDENT, "name");
}
/* a type's own name; a lowercase one is reported and taken anyway, so the errors do not cascade */
static u32 expect_type_name(const char *what) {
	if (at(T_IDENT)) { error_at(P, "expected %s, found name", what); return adv(); }
	return expect(T_TIDENT, what);
}

static void skip_nl(void) { while (at(T_NL) || at(T_SEMI)) adv(); }
/* `else` may start the next line. */
static int peek_past_nl(int k) {
	u32 q = P;
	while (K(q) == T_NL) q++;
	if (K(q) == k) { P = q; return 1; }
	return 0;
}

static u32 mk(int kind, u32 tok, u32 a, u32 b) {
	Node n = {(u8)kind, 0, 0, tok, a, b};
	vpush(nodes, n);
	return nodes.n - 1;
}
static u32 mkf(int kind, u32 tok, u32 a, u32 b, int flags, int aux) {
	u32 n = mk(kind, tok, a, b); nodes.v[n].flags = (u8)flags; nodes.v[n].aux = (uint16_t)aux; return n;
}

/* Lists are collected on a scratch stack and copied to extra in one piece. */
static VEC(u32) scratch;
static u32 list_begin(void) { return scratch.n; }
static u32 list_end(u32 mark, u32 *count) {
	u32 n = scratch.n - mark;
	u32 start = extra.n;
	vgrow(extra, n);
	if (n) memcpy(extra.v + extra.n, scratch.v + mark, n * sizeof(u32));
	extra.n += n;
	scratch.n = mark;
	*count = n;
	return start;
}
static u32 xput(u32 v) { vpush(extra, v); return extra.n - 1; }

static u32 parse_type(void);
static u32 parse_expr(void);
static u32 call_node(int kind, u32 tok, u32 callee, u32 args_start, u32 argc, const u32 *targs, u32 ntargs);
static u32 parse_block(void);
static u32 skip_body(void);
static u32 parse_stmt(void);
static int redo_as_use(void);
static u32 parse_unary(void);

#define COLD __attribute__((cold, noinline))
/* What a token does after an operand: nothing (the expression ends there), a tier 1..6, highest first: * / %,
   + -, .., comparisons, and, or, the tiers every language agrees on; or a bit operator or orelse, which mix
   with no other operator without parentheses; or a ? or as to repair. One load per operand. */
enum { OP_BIT = 7, OP_ORELSE, OP_QUESTION, OP_AS };
static const u8 op_class[T_COUNT] = {
	[T_STAR] = 6, [T_SLASH] = 6, [T_PERCENT] = 6, [T_PLUS] = 5, [T_MINUS] = 5, [T_DOTDOT] = 4, [T_DOTDOTEQ] = 4,
	[T_EQEQ] = 3, [T_NE] = 3, [T_LT] = 3, [T_LE] = 3, [T_GT] = 3, [T_GE] = 3, [T_AND] = 2, [T_OR] = 1,
	[T_AMP] = OP_BIT, [T_PIPE] = OP_BIT, [T_CARET] = OP_BIT, [T_SHL] = OP_BIT, [T_SHR] = OP_BIT,
	[T_ORELSE] = OP_ORELSE, [T_QUESTION] = OP_QUESTION, [T_AS] = OP_AS,
};
static u32 not_chain(u32 t, u32 e);
static int is_numeric_kw(int k) { return k >= T_INT_T && k <= T_BOOL_T; }

/* [pub] name: type pairs inside { }, separated by , or newlines. Only a struct declaration's
   fields can be pub (the rest are always public). */
/* the fields in { }, or in ( ) for an enum variant written Rust's way, reported and taken as { } */
static void parse_fields_in(u32 *start, u32 *count, int allow_pub, int open, int close) {
	expect(open, open == T_LBRACE ? "{" : "(");
	u32 mark = list_begin();
	skip_nl();
	while (!at(close) && !at(T_EOF)) {
		int pub = 0;
		if (at(T_PUB)) {
			if (!allow_pub) error_at(P, "pub on a field is only for struct declarations, the fields of enums, errors and anonymous structs are always public");
			adv(); pub = 1;
		}
		u32 name = expect(T_IDENT, "field name");
		expect(T_COLON, ":");
		u32 ty = parse_type();
		if (accept(T_EQ)) { error_at(P - 1, "fields have no defaults: write a fn that returns the struct"); parse_expr(); }
		vpush(scratch, mkf(N_FIELD, name, ty, NONE, pub ? F_PUB : 0, 0));
		if (!accept(T_COMMA)) { if (!at(T_NL) && !at(close)) { error_at(P, "expected , or newline after field"); break; } }
		skip_nl();
	}
	expect(close, close == T_RBRACE ? "}" : ")");
	*start = list_end(mark, count);
}
static void parse_fields(u32 *start, u32 *count, int allow_pub) { parse_fields_in(start, count, allow_pub, T_LBRACE, T_RBRACE); }

/* fixed limits the compiler keeps small buffers for; past them is an error, never a silent cut */
#define MAX_PARAMS 64
#define MAX_BLOCK_PARAMS 16
#define MAX_FOR_VARS 8
#define MAX_TYPE_ARGS 16
static void over_limit(u32 tok, u32 n, u32 max, const char *what) {
	if (n == max + 1) error_at(tok, "more than %u %s is not supported", max, what);
}

/* max: MAX_PARAMS for functions, MAX_BLOCK_PARAMS for a #block type */
static u32 parse_params(u32 *count, int allow_default, u32 max) {
	expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		u32 mt = P;
		int fl = accept(T_OWN) ? F_OWN : accept(T_MUT) ? F_MUT : 0;
		if (fl == F_MUT && max != MAX_PARAMS) error_at(mt, "a #block parameter cannot be mut: write { mut x => ... } at the block");
		if (fl && (at(T_OWN) || at(T_MUT))) { error_at(P, "a parameter is own or mut, not both"); adv(); }
		u32 name = expect(T_IDENT, "parameter name");
		expect(T_COLON, ":");
		u32 ty = parse_type();
		u32 def = NONE;
		if (allow_default && accept(T_EQ)) def = parse_expr();
		vpush(scratch, mkf(N_PARAM, name, ty, def, fl, 0));
		over_limit(name, scratch.n - mark, max, max == MAX_PARAMS ? "parameters" : "#block parameters");
		if (!accept(T_COMMA)) break;
	}
	expect(T_RPAREN, ")");
	return list_end(mark, count);
}

/* [N]T: a count that is one integer literal, ALL_CAPS name or mod::ALL_CAPS, then ] */
static int is_caps_tok(u32 p) {
	if (K(p) != T_IDENT) return 0;
	const char *s = str_of(TOKSTR(p)); int letter = 0;
	for (; *s; s++) { if (*s >= 'A' && *s <= 'Z') letter = 1; else if (!((*s >= '0' && *s <= '9') || *s == '_')) return 0; }
	return letter;
}
/* the count's token length, 0 when p does not start one */
static u32 fixed_count_at(u32 p) {
	if ((K(p) == T_INT || is_caps_tok(p)) && K(p + 1) == T_RBRACK) return 1;
	if (K(p) == T_IDENT && K(p + 1) == T_COLONCOLON && is_caps_tok(p + 2) && K(p + 3) == T_RBRACK) return 3;
	return 0;
}
/* in an expression, [N] starts a fixed-array type only when a type follows */
static int fixed_type_in_expr(void) {
	u32 c = at(T_LBRACK) ? fixed_count_at(P + 1) : 0;
	if (!c) return 0;
	u32 q = P + c + 2;
	int k = K(q);
	return is_numeric_kw(k) || k == T_TIDENT || k == T_LBRACK || k == T_STAR || k == T_QUESTION ||
		(k == T_IDENT && K(q + 1) == T_COLONCOLON);   /* [N]mod::T */
}
static int no_fill_args;   /* parsing the element type of [N]T(fill = x): the ( is not type arguments */

/* Camel { . Camel } [ ( type, ... ) ]; qualifier already consumed */
static u32 parse_type_name(u32 qual, int with_args) {
	u32 first = expect(T_TIDENT, "type name");
	u32 mark = list_begin();
	vpush(scratch, TOKSTR(first));
	while (at(T_DOT) && K(P + 1) == T_TIDENT) { adv(); vpush(scratch, TOKSTR(adv())); }
	u32 nnames = scratch.n - mark;
	u32 names[16]; for (u32 i = 0; i < nnames && i < 16; i++) names[i] = scratch.v[mark + i];
	scratch.n = mark;
	u32 args[16]; u32 nargs = 0;
	if (with_args && at(T_LPAREN) && !(no_fill_args && K(P + 1) == T_IDENT && K(P + 2) == T_EQ && !strcmp(str_of(TOKSTR(P + 1)), "fill"))) {
		adv();
		while (!at(T_RPAREN) && !at(T_EOF)) {
			u32 tk = P;
			u32 t = parse_type();
			if (nargs < MAX_TYPE_ARGS) args[nargs++] = t; else { nargs++; over_limit(tk, nargs, MAX_TYPE_ARGS, "type arguments"); nargs = MAX_TYPE_ARGS; }
			if (!accept(T_COMMA)) break;
		}
		expect(T_RPAREN, ")");
	}
	u32 start = extra.n;
	xput(nnames);
	for (u32 i = 0; i < nnames; i++) xput(names[i]);
	xput(nargs);
	for (u32 i = 0; i < nargs; i++) xput(args[i]);
	return mk(N_TY_NAME, first, qual, start);
}

static u32 parse_type_one(void);
static u32 parse_primary(void);
static void skip_stmt_rest(void);

/* `T or E` is sugar for Result(T, E); it binds looser than * and ? */
static u32 parse_type(void) {
	u32 t = P;
	u32 ok = parse_type_one();
	if (!at(T_OR)) return ok;
	adv();
	u32 e = parse_type_one();
	if (at(T_OR)) { error_at(P, "one error type only: make an error set, error E = A | B"); while (accept(T_OR)) parse_type_one(); }
	return mk(N_TY_RESULT, t, ok, e);
}

/* set while the parameters and result of a #builtin fn are parsed: only there `...` and #any are types */
static int builtin_sig;

/* *[T] is *Slice(T), *mut [T] is *mut Slice(T); *[N]T (a number or CONST inside) is a pointer to a fixed array.
   Kept out of line so the common type path stays small. */
__attribute__((noinline)) static u32 parse_slice_ptr(u32 t, int m) {
	u32 lb = adv();
	u32 el = parse_type();
	expect(T_RBRACK, "]");
	u32 start = extra.n;
	xput(1); xput(intern("Slice", 5)); xput(1); xput(el);
	u32 sl = mk(N_TY_NAME, lb, NONE, start);
	return mkf(N_TY_PTR, t, sl, 0, m, 0);
}

/* *fn(params) -> R: a pointer to a plain function. A parameter is `[own|mut] [name:] type`; the names are
   documentation only. */
static u32 parse_fn_type(u32 t, int m) {
	if (m) error_at(t, "a function pointer is never mut: write *fn(...)");
	adv();
	expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		int fl = accept(T_OWN) ? F_OWN : accept(T_MUT) ? F_MUT : 0;
		u32 name = NONE;
		if (at(T_IDENT) && K(P + 1) == T_COLON) { name = adv(); adv(); }
		u32 first = P;
		u32 ty = parse_type();
		vpush(scratch, mkf(N_PARAM, name == NONE ? first : name, ty, NONE, fl, name == NONE ? 1 : 0));
		over_limit(first, scratch.n - mark, MAX_PARAMS, "parameters");
		if (!accept(T_COMMA)) break;
	}
	expect(T_RPAREN, ")");
	u32 c; u32 s = list_end(mark, &c);
	u32 ret = NONE;
	if (accept(T_ARROW)) ret = parse_type();
	u32 rec = extra.n; xput(s); xput(c); xput(ret);
	return mk(N_TY_FN, t, rec, 0);
}

static u32 parse_type_one(void) {
	u32 t = P;
	if (accept(T_OWN)) {
		/* own File: the prefix of a type declared own struct, enum or error; it sits on the name */
		u32 in = parse_type_one();
		if (NK(in) == N_TY_NAME || NK(in) == N_TY_NUM) nodes.v[in].flags |= F_OWN;   /* own int: the checker names it plain */
		else error_at(t, "own goes before the type name: *own File, ?own File, Array(own File)");
		return in;
	}
	if (at(T_DOTDOT) && K(P + 1) == T_DOT) {
		adv(); adv();
		if (!builtin_sig) error_at(t, "... is only for #builtin fn declarations in std");
		return mkf(N_TY_ANY, t, 0, 0, 0, 1);
	}
	if (at(T_DIRECTIVE) && strcmp(str_of(TOKSTR(P)), "#any") == 0) {
		adv();
		if (!builtin_sig) error_at(t, "#any is only for #builtin fn declarations in std");
		return mkf(N_TY_ANY, t, 0, 0, 0, 0);
	}
	if (is_numeric_kw(cur())) { adv(); return mkf(N_TY_NUM, t, 0, 0, 0, K(t) - T_INT_T); }
	if (accept(T_STAR)) {
		int m = accept(T_MUT) ? F_MUT : 0;
		if (at(T_FN)) return parse_fn_type(t, m);
		if (at(T_LBRACK) && !fixed_count_at(P + 1)) return parse_slice_ptr(t, m);
		u32 in = parse_type_one();
		return mkf(N_TY_PTR, t, in, 0, m, 0);
	}
	if (accept(T_QUESTION)) { u32 in = parse_type_one(); return mk(N_TY_OPT, t, in, 0); }
	if (at(T_LBRACK) && fixed_count_at(P + 1)) {
		adv(); u32 cnt = parse_primary(); expect(T_RBRACK, "]");
		u32 el = parse_type_one();
		return mk(N_TY_FIXED, t, el, cnt);
	}
	if (at(T_STRUCT)) { adv(); u32 s, c; parse_fields(&s, &c, 0); return mk(N_TY_ANON, t, s, c); }
	if (at(T_DIRECTIVE) && strcmp(str_of(TOKSTR(P)), "#block") == 0) {
		saw_block_type = 1;
		adv(); u32 c; u32 s = parse_params(&c, 0, MAX_BLOCK_PARAMS);
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		u32 rec = extra.n; xput(s); xput(c); xput(ret);
		return mk(N_TY_BLOCK, t, rec, 0);
	}
	if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) {
		u32 q = TOKSTR(adv()); adv();
		return parse_type_name(q, 1);
	}
	if (at(T_TIDENT)) return parse_type_name(NONE, 1);
	const char *foreign = at(T_IDENT) ? str_of(TOKSTR(P)) : "";
	const char *replacement = !strcmp(foreign, "string") || !strcmp(foreign, "str") ? "Str" :
		!strcmp(foreign, "float") || !strcmp(foreign, "double") ? "f64" :
		!strcmp(foreign, "byte") ? "u8" : !strcmp(foreign, "boolean") ? "bool" : NULL;
	if (replacement) error_at(P, "there is no %s type: write %s", foreign, replacement);
	else if (!strcmp(foreign, "char")) error_at(P, "there is no char type: use u8 for a byte or Str for text");
	else if (!strcmp(foreign, "void")) error_at(P, "a function with no result has no ->; omit -> void");
	else error_at(P, "expected a type, found %s", at(T_IDENT) ? "snake_case name" : tok_name(cur()));
	adv();
	return mkf(N_TY_NUM, t, 0, 0, 0, 0);
}

/* ---- expressions ---- */

static u32 parse_args(u32 *count) {
	expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		u32 a;
		if (at(T_IDENT) && K(P + 1) == T_EQ) { u32 name = adv(); adv(); a = mk(N_NAMED, name, parse_expr(), 0); }
		else a = parse_expr();
		vpush(scratch, a);
		if (!accept(T_COMMA)) break;
	}
	expect(T_RPAREN, ")");
	return list_end(mark, count);
}
static u32 args_record(u32 start, u32 count) {
	u32 r = extra.n;
	xput(count);
	for (u32 i = 0; i < count; i++) xput(extra.v[start + i]);
	return r;
}

static u32 parse_then_body(void);
static u32 parse_if(int as_expr);

/* { a, b -> ... }, the arrow of Kotlin and Java: reported, and read as => */
static COLD void arrow_block(u32 r) {
	error_at(r, "a block's parameters end with =>: { a, b => ... }");
	toks.v[r].kind = T_FATARROW;
}

static u32 parse_value_cases(void);
VecU32 case_checks;
static int value_cases_seen;   /* parse_value_cases ran: the if whose condition it ends lowers it */
static u32 parse_block_expr(void) {
	if (K(P - 1) == T_EQEQ) return parse_value_cases();   /* if x == { 1 { ... } else { ... } } */
	u32 t = adv(); /* { */
	/* parameters: name {, name} => */
	u32 q = P; int has_params = 0;
	while (K(q) == T_NL) q++;
	{
		u32 r = q;
		while (K(r) == T_IDENT || K(r) == T_OWN || K(r) == T_MUT) { if (K(r) == T_OWN || K(r) == T_MUT) r++; r++; if (K(r) == T_COMMA) r++; else break; }
		if (K(r) == T_FATARROW && r != q) has_params = 1;
		else if (K(r) == T_ARROW && r != q) { arrow_block(r); has_params = 1; }
	}
	u32 ptoks[16]; u32 np = 0;
	if (K(q) == T_FATARROW) { error_at(q, "unexpected =>"); P = q + 1; has_params = 0; }
	if (has_params) {
		P = q;
		while (!at(T_FATARROW)) { accept(T_OWN); u32 m = accept(T_MUT) ? MUT_BIT : 0; u32 nt = expect(T_IDENT, "block parameter"); if (np < MAX_BLOCK_PARAMS) ptoks[np++] = nt | m; else error_at(nt, "more than %u block parameters is not supported", MAX_BLOCK_PARAMS); if (!accept(T_COMMA)) break; }
		expect(T_FATARROW, "=>");
	}
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		vpush(scratch, parse_stmt());
		if (!at(T_RBRACE) && !at(T_NL) && !at(T_SEMI) && !redo_as_use()) { error_at(P, "expected newline after statement, found %s", tok_name(cur())); adv(); }
		skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 s = list_end(mark, &c);
	u32 body = mk(N_BLOCK, t, s, c);
	u32 rec = extra.n;
	xput(np);
	for (u32 i = 0; i < np; i++) xput(ptoks[i]);
	xput(body);
	return mk(N_BLOCKEXPR, t, rec, 0);
}

/* At `(` after a type name in an expression: are these the type arguments of a constructor
   call, Pool(Ship).make(8)? Yes when every argument starts like a type, none is named, and
   `.name(` follows the closing paren. A struct literal names its fields, so it never matches. */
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

/* #embed("path"): the file's bytes, read now and interned like a string literal. The path is
   relative to the folder of the file that holds the directive. */
int parse_no_embed;   /* pomar fmt: the files are not read */
static u32 parse_embed(u32 t) {
	expect(T_LPAREN, "(");
	if (!at(T_STR)) { error_at(P, "#embed takes a string literal path"); while (!at(T_RPAREN) && !at(T_NL) && !at(T_EOF)) adv(); if (at(T_RPAREN)) adv(); return mk(N_BOOL, t, 0, 0); }
	const char *rel = str_of(TOKSTR(P));
	adv();
	expect(T_RPAREN, ")");
	if (parse_no_embed) return mk(N_EMBED, t, TOKSTR(t), 0);
	char path[8192];
	const char *mp = mods.v[mod_id].path, *sl = strrchr(mp, '/');
	if (rel[0] == '/' || !sl) snprintf(path, sizeof path, "%s", rel);
	else snprintf(path, sizeof path, "%.*s/%s", (int)(sl - mp), mp, rel);
	FILE *f = fopen(path, "rb");
	long n = -1;
	if (f && fseek(f, 0, SEEK_END) == 0) { n = ftell(f); fseek(f, 0, SEEK_SET); }
	char *b = n >= 0 && n < (long)UINT32_MAX ? xrealloc(NULL, (size_t)n + 1) : NULL;
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
	if (f) fclose(f);
	if (!b) { error_at(t, "#embed cannot read %s", path); return mk(N_BOOL, t, 0, 0); }
	StrId id = intern(b, (u32)n);
	free(b);
	return mk(N_EMBED, t, id, 0);
}

/* #build("key"): one fact about this build, a bool or Str literal. Only std/build.pmr's statics use it. */
int build_value(const char *key, const char **str);   /* main.c: 0 or 1, 2 for a Str in *str, -1 for no such key */
static u32 parse_build(u32 t) {
	expect(T_LPAREN, "(");
	if (!at(T_STR)) { error_at(P, "#build takes a string literal"); return mk(N_BOOL, t, 0, 0); }
	const char *key = str_of(TOKSTR(P));
	adv();
	expect(T_RPAREN, ")");
	if (parse_no_embed) return mk(N_BOOL, t, 0, 0);   /* pomar fmt: any file, nothing is built */
	if (!mods.v[mod_id].is_std) { error_at(t, "#build is for std/build.pmr: import \"std/build\" and use build::DEBUG, build::OS, ..."); return mk(N_BOOL, t, 0, 0); }
	const char *s = NULL;
	int v = build_value(key, &s);
	if (v < 0) { error_at(t, "#build has no key %s", key); return mk(N_BOOL, t, 0, 0); }
	if (v == 2) return mk(N_STR, t, intern(s, (u32)strlen(s)), 0);
	return mkf(N_BOOL, t, 0, 0, 0, v);
}

/* no expression starts here: the error, with a hint for the habits that reach this point */
/* mut x.f(...) marks x, the receiver of the call it covers: the call is (&mut x).f(...), or (mut p).f(...) for a
   pointer, which the checker tells apart. In a chain that is the last call, mut a.get().put(v) marks a.get();
   parentheses pick another, (mut a.get().fix()).show(). Without a call it is the mark of a pointer argument, f(mut p) */
static u32 mut_mark(u32 t, u32 e) {
	u32 x = e;
	while (NK(x) == N_FIELDX || NK(x) == N_INDEX) x = NA(x);
	if (NK(x) != N_DOTCALL) return mkf(N_MARK, t, e, 0, 0, MARK_MUT);
	u32 m = mkf(N_MARK, t, NA(x), 0, F_RECVMUT, MARK_MUT);   /* mkf may move nodes.v */
	nodes.v[x].a = m;
	return e;
}

/* the receiver mark mut_mark moved into the chain e, or NONE */
static u32 recv_mark_of(u32 e) {
	u32 x = e;
	while (NK(x) == N_FIELDX || NK(x) == N_INDEX) x = NA(x);
	if (NK(x) != N_DOTCALL) return NONE;
	u32 r = NA(x);
	return NK(r) == N_MARK && (NF(r) & F_RECVMUT) ? r : NONE;
}

/* (&mut x).f(): reported with mut x.f(), and taken as it; (#unsafe &mut g).f() with #unsafe mut g.f() */
static COLD u32 paren_mut_recv(u32 e) {
	u32 in = NA(e);
	Module *m = &mods.v[toks.v[NT(in)].mod];
	u32 a = toks.v[NT(e)].off, b = toks.v[P - 1].off;   /* from the & or mut to the ) */
	u32 from = toks.v[NT(in)].off;
	while (from > a && m->src[from - 1] != ' ' && m->src[from - 1] != '(') from--;
	const char *fn = K(P + 1) == T_IDENT ? str_of(TOKSTR(P + 1)) : "f";
	int uns = (NF(e) & F_UNSAFEFN) != 0;
	error_at(NT(e), "write %smut %.*s.%s(...)", uns ? "#unsafe " : "", (int)(b - from), m->src + from, fn);
	n_repaired++;
	return mkf(N_MARK, NT(e), in, 0, F_RECVMUT | (uns ? F_UNSAFEFN : 0), MARK_MUT);
}

__attribute__((cold, noinline)) static u32 primary_error(u32 t) {
	if (at(T_PIPE)) error_at(P, "there are no |a, b| lambdas: write { a, b => a < b }");
	else if (at(T_DOT) && K(P + 1) == T_INT) error_at(P, "a float needs a leading digit: write 0.5 instead of .5");
	else if ((at(T_INT_T) || at(T_I64_T)) && (K(P + 1) == T_DOT || K(P + 1) == T_COLONCOLON))
		error_at(P, "integer limits live in math: import \"std/math\" and write math::MAX_INT");
	else if (at(T_FN)) { error_at(P, "there are no nested functions: declare it at the top level, or pass a { x => ... } block"); skip_stmt_rest(); return mk(N_BOOL, t, 0, 0); }
	else if (at(T_LOOP) || at(T_WHILE) || at(T_FOR)) { error_at(P, "%s is a statement, not a value: declare let mut v first and set it in the loop", tok_name(cur())); skip_stmt_rest(); return mk(N_BOOL, t, 0, 0); }
	else error_at(P, "expected an expression, found %s", tok_name(cur()));
	adv();
	return mk(N_BOOL, t, 0, 0);
}

static u32 parse_primary(void) {
	u32 t = P;
	switch (cur()) {
	case T_INT: adv(); return mk(N_INT, t, TOKSTR(t), 0);
	case T_FLOAT: adv(); return mk(N_FLOAT, t, TOKSTR(t), 0);
	case T_CHAR: adv(); return mk(N_CHAR, t, TOKSTR(t), 0);
	case T_STR: adv(); return mk(N_STR, t, TOKSTR(t), 0);
	case T_STR_HEAD: {
		/* "a ${x} b" is fmt("a ", x, " b"): the pieces and the expressions as the arguments, empty pieces dropped */
		u32 mark = list_begin();
		for (;;) {
			u32 p = adv();
			if (str_len(TOKSTR(p))) vpush(scratch, mk(N_STR, p, TOKSTR(p), 0));
			if (K(p) == T_STR_TAIL) break;
			if (at(T_STR_MID) || at(T_STR_TAIL)) { error_at(P, "empty ${} in a string"); continue; }
			vpush(scratch, parse_expr());
			if (!at(T_STR_MID) && !at(T_STR_TAIL)) {
				if (at(T_COLON)) {   /* the suffix is reported and skipped, the string goes on */
					error_at(P, "interpolation has no format suffix: write ${with_decimals(x, 2)} instead of ${x:.2}");
					while (!at(T_STR_MID) && !at(T_STR_TAIL) && !at(T_NL) && !at(T_EOF)) adv();
					if (at(T_STR_MID) || at(T_STR_TAIL)) continue;
				} else error_at(P, "expected } to close the ${ in the string");
				break;
			}
		}
		u32 c; u32 s = list_end(mark, &c);
		u32 callee = mk(N_IDENT, t, intern_c("fmt"), 0);
		u32 n = call_node(N_CALL, t, callee, s, c, NULL, 0);
		nodes.v[n].aux = CALL_ISTR;
		return n;
	}
	case T_TRUE: adv(); return mkf(N_BOOL, t, 0, 0, 0, 1);
	case T_FALSE: adv(); return mkf(N_BOOL, t, 0, 0, 0, 0);
	case T_IDENT:
		adv();
		if (at(T_COLONCOLON)) {
			adv();
			if (at(T_TIDENT)) {
				u32 ty = parse_type_name(TOKSTR(t), K(P + 1) == T_LPAREN && type_args_then_call_at(P + 1));
				return mk(N_TYPEREF, NT(ty), ty, 0);
			}
			u32 nt = expect(T_IDENT, "name after ::");
			return mk(N_QUAL, nt, TOKSTR(t), TOKSTR(nt));
		}
		return mk(N_IDENT, t, TOKSTR(t), 0);
	case T_TIDENT: {
		u32 ty = parse_type_name(NONE, K(P + 1) == T_LPAREN && type_args_then_call_at(P + 1));
		if (at(T_LBRACE) && K(P + 1) == T_IDENT && (K(P + 2) == T_EQ || K(P + 2) == T_COLON)) {
			/* Point { x = 1 }: a literal written the C way */
			error_at(P, "struct literal uses parentheses: %s(%s = ...)", str_of(TOKSTR(t)), str_of(TOKSTR(P + 1)));
			int depth = 0;
			do { if (at(T_LBRACE)) depth++; else if (at(T_RBRACE)) depth--; adv(); } while (depth > 0 && !at(T_EOF));
		}
		return mk(N_TYPEREF, t, ty, 0);
	}
	case T_LPAREN: {
		adv();
		u32 e = parse_expr();
		if (at(T_COMMA)) {
			error_at(P, "there are no tuples: write a struct");
			int depth = 1;
			while (!at(T_EOF) && depth) { if (at(T_LPAREN)) depth++; else if (at(T_RPAREN)) depth--; if (depth) adv(); }
		}
		expect(T_RPAREN, ")");
		if (at(T_DOT) && NK(e) == N_ADDR && (NF(e) & F_MUT)) e = paren_mut_recv(e);
		else if (at(T_DOT) && NK(e) == N_MARK && NX(e) == MARK_MUT) nodes.v[e].flags |= F_RECVMUT;   /* (mut a).grow(n): a, value or pointer */
		return e;
	}
	case T_LBRACK: {
		if (fixed_type_in_expr()) {
			/* [N]T(fill = x) or [N]T[a, b, c] */
			int save = no_fill_args; no_fill_args = 1;
			u32 ty = parse_type_one();
			no_fill_args = save;
			u32 mark = list_begin();
			u32 kind;
			if (at(T_LPAREN)) {
				adv(); kind = 0;
				if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "fill") && K(P + 1) == T_EQ) { adv(); adv(); }
				else error_at(P, "a fixed array takes (fill = x) or [elements]");
				vpush(scratch, parse_expr());
				expect(T_RPAREN, ")");
			} else if (at(T_LBRACK)) {
				adv(); kind = 1;
				while (!at(T_RBRACK) && !at(T_EOF)) { vpush(scratch, parse_expr()); if (!accept(T_COMMA)) break; }
				expect(T_RBRACK, "]");
			} else { kind = 1; error_at(P, "a fixed array takes (fill = x) or [elements]"); }
			u32 c; u32 s = list_end(mark, &c);
			u32 rec = extra.n; xput(kind); xput(c);
			for (u32 i = 0; i < c; i++) xput(extra.v[s + i]);
			return mk(N_FIXEDLIT, t, ty, rec);
		}
		adv();
		u32 mark = list_begin();
		while (!at(T_RBRACK) && !at(T_EOF)) { vpush(scratch, parse_expr()); if (!accept(T_COMMA)) break; }
		expect(T_RBRACK, "]");
		u32 c; u32 s = list_end(mark, &c);
		return mk(N_ARRAYLIT, t, s, c);
	}
	case T_LBRACE: return parse_block_expr();
	case T_IF: return parse_if(1);
	case T_ARENA: adv(); return mkf(N_ARENA, t, parse_block(), 0, 0, 1);
	case T_INT_T: case T_UINT_T: case T_USIZE_T: case T_ISIZE_T: case T_I8_T: case T_I16_T: case T_I32_T: case T_I64_T:
	case T_U8_T: case T_U16_T: case T_U32_T: case T_U64_T: case T_F32_T: case T_F64_T:
		if (K(P + 1) == T_LPAREN) {
			/* u8(x): a checked conversion; a numeric type keyword before ( can be nothing else */
			adv(); adv();
			u32 ty = mkf(N_TY_NUM, t, 0, 0, 0, K(t) - T_INT_T);
			u32 e = parse_expr();
			expect(T_RPAREN, ")");
			return mkf(N_CAST, t, ty, e, 0, 2);
		}
		break;
	case T_STRUCT: {
		adv();
		u32 c; u32 s = parse_args(&c);
		return mk(N_ANONLIT, t, s, c);
	}
	case T_DIRECTIVE: {
		const char *d = str_of(TOKSTR(t));
		adv();
		if (!strcmp(d, "#cast") || !strcmp(d, "#bitcast")) {
			expect(T_LPAREN, "(");
			u32 ty = parse_type();
			expect(T_COMMA, ",");
			u32 e = parse_expr();
			expect(T_RPAREN, ")");
			return mkf(N_CAST, t, ty, e, 0, d[1] == 'b');
		}
		if (!strcmp(d, "#sizeof")) { expect(T_LPAREN, "("); u32 ty = parse_type(); expect(T_RPAREN, ")"); return mk(N_SIZEOF, t, ty, 0); }
		if (!strcmp(d, "#embed")) return parse_embed(t);
		if (!strcmp(d, "#here")) return mk(N_HERE, t, 0, 0);
		if (!strcmp(d, "#build")) return parse_build(t);
		if (!strcmp(d, "#unsafe")) {
			u32 e = parse_unary();
			/* #unsafe &mut g: the mark rides on the &mut, so the call-site rules still see an &mut */
			if (NK(e) == N_ADDR && (NF(e) & F_MUT)) { nodes.v[e].flags |= F_UNSAFEFN; return e; }
			/* #unsafe mut g.f(): the mark rides on g, the receiver the mut moved to */
			if (K(t + 1) == T_MUT) { u32 r = recv_mark_of(e); if (r != NONE) { nodes.v[r].flags |= F_UNSAFEFN; return e; } }
			return mk(N_UNSAFE, t, e, 0);
		}
		error_at(t, "unknown directive %s", d);
		return mk(N_BOOL, t, 0, 0);
	}
	}
	return primary_error(t);
}

/* At `[`: does the matching `]` come right before `(`? Then the brackets hold type
   arguments of a call, f[T](x); otherwise they index. Safe because nothing is called
   through an index (there are no function values). */
static int targs_ahead(void) {
	u32 q = P; int depth = 0;
	for (; K(q) != T_EOF; q++) {
		int k = K(q);
		if (k == T_LPAREN || k == T_LBRACK) depth++;
		else if (k == T_RPAREN || k == T_RBRACK) { if (--depth == 0) return k == T_RBRACK && K(q + 1) == T_LPAREN; }
	}
	return 0;
}

/* `[T, U]` before call arguments; returns the count, types in out (at most 16) */
static u32 parse_targs(u32 *out) {
	adv(); /* [ */
	u32 n = 0;
	while (!at(T_RBRACK) && !at(T_EOF)) {
		u32 t = parse_type();
		if (n < 16) out[n++] = t; else error_at(P, "at most 16 type arguments");
		if (!accept(T_COMMA)) break;
	}
	expect(T_RBRACK, "]");
	return n;
}

/* a call's argument record, then (flagged F_TARGS) [ntargs, type nodes...] right after it */
static u32 call_node(int kind, u32 tok, u32 callee, u32 args_start, u32 argc, const u32 *targs, u32 ntargs) {
	u32 rec = args_record(args_start, argc);
	if (ntargs) { xput(ntargs); for (u32 i = 0; i < ntargs; i++) xput(targs[i]); }
	u32 n = mk(kind, tok, callee, rec);
	if (ntargs) nodes.v[n].flags |= F_TARGS;
	return n;
}

static u32 parse_postfix(void) {
	u32 e = parse_primary();
	for (;;) {
		u32 targs[16]; u32 nt = 0;
		if (at(T_DOT) && K(P + 1) == T_IDENT) {
			adv(); u32 name = adv();
			if (at(T_LBRACK) && targs_ahead()) nt = parse_targs(targs);
			if (at(T_LPAREN)) { u32 c; u32 s = parse_args(&c); e = call_node(N_DOTCALL, name, e, s, c, targs, nt); }
			else e = mk(N_FIELDX, name, e, 0);
		} else if (at(T_LBRACK) && targs_ahead()) {
			u32 t = P;
			nt = parse_targs(targs);
			u32 c; u32 s = parse_args(&c);
			e = call_node(N_CALL, t, e, s, c, targs, nt);
		} else if (at(T_LBRACK)) {
			u32 t = adv();
			u32 i = parse_expr();
			expect(T_RBRACK, "]");
			e = mk(N_INDEX, t, e, i);
		} else if (at(T_LPAREN)) {
			u32 t = P;
			u32 c; u32 s = parse_args(&c);
			e = call_node(N_CALL, t, e, s, c, NULL, 0);
		} else break;
	}
	return e;
}

static u32 parse_unary(void) {
	u32 t = P;
	switch (cur()) {
	case T_PLUS:
		if (P > 0 && K(P - 1) == T_PLUS) { error_at(t, "there is no ++: write set i += 1"); adv(); return mk(N_BOOL, t, 0, 0); }
		break;
	case T_MINUS: adv(); return mkf(N_UN, t, parse_unary(), 0, 0, T_MINUS);
	case T_NOT: {
		adv();
		u32 e = mkf(N_UN, t, parse_unary(), 0, 0, T_NOT);
		/* not a == b reads two ways; not a and b reads one way everywhere, so and/or are fine */
		int c = op_class[cur()];
		if (c > 2 && c <= OP_ORELSE) return not_chain(t, e);
		return e;
	}
	case T_TILDE: adv(); return mkf(N_UN, t, parse_unary(), 0, 0, T_TILDE);
	case T_STAR:
		if (P > 0 && K(P - 1) == T_STAR) error_at(t - 1, "there is no **: write pow(a, b)");
		adv(); return mk(N_DEREF, t, parse_unary(), 0);
	case T_AMP: { adv(); int m = accept(T_MUT) ? F_MUT : 0; return mkf(N_ADDR, t, parse_unary(), 0, m, 0); }
	case T_IN: {   /* in(dest) covers the whole following expression, including an orelse fallback */
		adv();
		expect(T_LPAREN, "(");
		u32 d = parse_expr();
		expect(T_RPAREN, ")");
		return mk(N_IN, t, d, parse_expr());
	}
	case T_OWN: adv(); return mkf(N_MARK, t, parse_unary(), 0, 0, MARK_OWN);
	case T_MUT: adv(); return mut_mark(t, parse_unary());
	}
	return parse_postfix();
}

/* The right side of orelse: return/break/continue, a block, `name block`, or an expression. */
static u32 parse_orelse_rhs(u32 *kind, u32 *bind) {
	*bind = NONE;
	if (at(T_IDENT) && K(P + 1) == T_LBRACE) { *bind = adv(); *kind = ORELSE_BLOCK; return parse_block(); }
	if (at(T_LBRACE)) { *kind = ORELSE_BLOCK; return parse_block(); }
	*kind = ORELSE_EXPR;
	if (at(T_RETURN) || at(T_BREAK) || at(T_CONTINUE)) return parse_stmt();
	return parse_unary();
}


/* x?: not a form. Reported, and taken as x orelse e { return e }, so the checker runs in the same pass. */
static COLD u32 repair_question(u32 lhs) {
	u32 q = adv();
	int k = cur();
	if (k == T_IDENT || k == T_TIDENT || k == T_INT || k == T_FLOAT || k == T_STR || k == T_LPAREN || k == T_MINUS || k == T_TRUE || k == T_FALSE) {
		u32 start = P;
		u32 yes = parse_expr();
		if (accept(T_COLON)) {
			u32 no_start = P, no = parse_expr();
			Module *m = &mods.v[toks.v[q].mod];
			u32 first = lhs;
			while (NK(first) == N_BIN || NK(first) == N_CALL || NK(first) == N_DOTCALL || NK(first) == N_FIELDX || NK(first) == N_INDEX) first = NA(first);
			u32 a = toks.v[NT(first)].off, b = toks.v[q].off;
			u32 c = toks.v[start].off, d = toks.v[no_start - 1].off;
			u32 e = toks.v[no_start].off, f = toks.v[P - 1].off + tok_len(P - 1);
			while (b > a && m->src[b - 1] == ' ') b--;
			while (d > c && m->src[d - 1] == ' ') d--;
			error_at(q, "there is no ternary ?: write if %.*s then %.*s else %.*s", (int)(b-a), m->src+a, (int)(d-c), m->src+c, (int)(f-e), m->src+e);
			u32 rec = extra.n; xput(yes); xput(no);
			n_repaired++;
			return mk(N_IF, q, lhs, rec);
		}
		error_at(q, "there is no ternary ?: write if condition then value else other");
		return lhs;
	}
	if (k == T_DOT && K(P + 1) == T_IDENT) {   /* a?.b */
		error_at(q, "there is no ?.: write if let v = x { v.%s }, or (x orelse return).%s", str_of(TOKSTR(P + 1)), str_of(TOKSTR(P + 1)));
		adv(); adv();
		return lhs;
	}
	error_at(q, "there is no ?: write orelse e { return e }");
	n_repaired++;
	Tok t_ = {T_IDENT, 0, toks.v[q].mod, toks.v[q].off};
	vpush(toks, t_); vpush(tok_val, intern_c("e"));
	u32 e = toks.n - 1;
	u32 ret = mk(N_RETURN, e, mk(N_IDENT, e, TOKSTR(e), 0), 0);
	u32 mark = list_begin();
	vpush(scratch, ret);
	u32 c; u32 st = list_end(mark, &c);
	u32 rec = extra.n; xput(ORELSE_BLOCK); xput(e); xput(mk(N_BLOCK, e, st, c));
	return mk(N_ORELSE, q, lhs, rec);
}

/* x as f64: reported, and taken as f64(x) */
static COLD u32 repair_as_num(u32 lhs) {
	u32 t = adv();
	u32 ty = adv();
	Module *m = &mods.v[toks.v[t].mod];
	u32 a = toks.v[NT(lhs)].off, b = toks.v[t - 1].off + tok_len(t - 1);
	error_at(t, "there is no as: write %s(%.*s)", tok_name(K(ty)), (int)(b - a), m->src + a);
	n_repaired++;
	return mkf(N_CAST, t, mkf(N_TY_NUM, ty, 0, 0, 0, K(ty) - T_INT_T), lhs, 0, 2);
}

/* minp: the lowest tier this level takes; mixed: an error was reported in this expression already */
/* not a == b: reported with both readings; from is the not, op the first operator after its operand */
static COLD void not_needs_parens(u32 from, u32 op) {
	Module *m = &mods.v[toks.v[from].mod];
	u32 a = toks.v[from + 1].off, b = toks.v[op].off, c = toks.v[P - 1].off + tok_len(P - 1);
	while (b > a && (m->src[b - 1] == ' ' || m->src[b - 1] == '\t')) b--;
	error_at(from, "not needs parentheses: write not (%.*s) or (not %.*s) %.*s", (int)(c - a), m->src + a, (int)(b - a), m->src + a,
		(int)(c - toks.v[op].off), m->src + toks.v[op].off);
}

/* the tokens from..to are one parenthesized group */
static int paren_wrapped(u32 from, u32 to) {
	if (K(from) != T_LPAREN || K(to) != T_RPAREN) return 0;
	int depth = 0;
	for (u32 q = from; q <= to; q++) {
		if (K(q) == T_LPAREN) depth++;
		else if (K(q) == T_RPAREN && --depth == 0) return q == to;
	}
	return 0;
}

/* an operand made by arithmetic or a range, bare (tier > 3) or in parentheses */
static int arith_operand(u32 node, int tier) {
	return tier > 3 || (tier == 0 && NK(node) == N_BIN && op_class[NX(node)] > 3 && op_class[NX(node)] <= 6);
}

/* a == b and i + 1 < n: an operand of and/or is a value or a comparison of values, anything wider is wrapped
   as one unit so each side of the and reads as one chunk. op is the and/or, from..to the operand's tokens,
   cmp its comparison or NONE; (i + 1) < n is suggested as (i + 1 < n), with the inner parentheses dropped. */
static COLD void operand_needs_parens(u32 op, u32 from, u32 to, u32 cmp) {
	Module *m = &mods.v[toks.v[from].mod];
	u32 l0 = from, l1 = cmp == NONE ? to : cmp - 1, r0 = cmp + 1, r1 = to;
	if (cmp != NONE && paren_wrapped(l0, l1)) { l0++; l1--; }
	if (cmp != NONE && paren_wrapped(r0, r1)) { r0++; r1--; }
	u32 a = toks.v[l0].off, b = toks.v[l1].off + tok_len(l1);
	if (cmp == NONE) {
		error_at(from, "an operand of %s needs parentheses: write (%.*s)", tok_name(K(op)), (int)(b - a), m->src + a);
		return;
	}
	u32 c = toks.v[r0].off, d = toks.v[r1].off + tok_len(r1);
	error_at(from, "an operand of %s needs parentheses: write (%.*s %s %.*s)", tok_name(K(op)), (int)(b - a), m->src + a,
		tok_name(K(cmp)), (int)(d - c), m->src + c);
}

/* A chain that mixes tiers, a bit operator, orelse, a repair, or a not before an operator: the operators waiting
   for their right operand sit on a small stack, at most one per tier. Entered from parse_expr with lhs parsed and,
   when pt is a token, the operator pt (kind pk, tier pc) and its right operand rhs parsed too, the next token
   being an operator of another tier. not_at: an operand that is a not, to report when an operator follows it. */
static u32 parse_expr_mixed(u32 lhs, u32 start, u32 pt, int pk, int pc, u32 rhs, u32 rstart) {
	int lhs_tier = 0;      /* the tier of the operator that made lhs here, 0 for an operand */
	u32 lhs_wide = NONE;   /* lhs is a comparison with an arithmetic or range operand: its token, not a plain operand of and/or */
	u32 lhs_start = start; /* the first token of lhs */
	u32 sv[8], st[8], sstart[8]; int sop[8], stier[8], sltier[8]; u32 swide[8]; int sp = 0;   /* waiting: left operand, its first token, tier and wideness; token, operator, tier */
	int chain = -1;        /* the untiered operator of this chain */
	int tiered = 0, mixed = 0;
	if (pt != NONE) { sv[0] = lhs; st[0] = pt; sstart[0] = start; sop[0] = pk; stier[0] = pc; sltier[0] = 0; swide[0] = NONE; sp = 1; lhs = rhs; lhs_start = rstart; tiered = 1; }
#define PUSH(t, k, c) do { sv[sp] = lhs; st[sp] = (t); sstart[sp] = lhs_start; sop[sp] = (k); stier[sp] = (c); sltier[sp] = lhs_tier; swide[sp] = lhs_wide; sp++; } while (0)
#define REDUCE_TO(c) while (sp && stier[sp - 1] >= (c)) { \
		sp--; \
		if (stier[sp] == 3) lhs_wide = arith_operand(lhs, lhs_tier) || arith_operand(sv[sp], sltier[sp]) ? st[sp] : NONE; \
		else if (stier[sp] <= 2) { \
			if (lhs_tier > 3 || lhs_wide != NONE) operand_needs_parens(st[sp], lhs_start, P - 1, lhs_wide); \
			if (sltier[sp] > 3 || swide[sp] != NONE) operand_needs_parens(st[sp], sstart[sp], st[sp] - 1, swide[sp]); \
			lhs_wide = NONE; \
		} else lhs_wide = NONE; \
		lhs = mkf(N_BIN, st[sp], sv[sp], lhs, 0, sop[sp]); lhs_tier = stier[sp]; lhs_start = sstart[sp]; \
	}
	for (;;) {
		int k = cur();
		int c = op_class[k];
		if (!c) break;
		if (c == OP_QUESTION) { REDUCE_TO(1); lhs = repair_question(lhs); lhs_tier = 0; continue; }
		if (c == OP_AS) { if (!is_numeric_kw(K(P + 1))) break; REDUCE_TO(1); lhs = repair_as_num(lhs); lhs_tier = 0; continue; }
		if (c <= 6) {
			if (chain != -1 && !mixed) { mixed = 1; error_at(P, "mixed operators need parentheses"); }
			REDUCE_TO(c);
			u32 t = adv();
			if (c == 3 && lhs_tier == 3) error_at(t, "comparison chains are not allowed, use parentheses");
			PUSH(t, k, c);
			lhs_start = P; lhs = parse_unary(); lhs_tier = 0; lhs_wide = NONE;
			tiered = 1;
			continue;
		}
		if ((tiered || (chain != -1 && chain != k)) && !mixed) { mixed = 1; error_at(P, "mixed operators need parentheses"); }
		REDUCE_TO(1);
		chain = k;
		u32 t = adv();
		lhs_wide = NONE;
		if (c == OP_ORELSE) {
			u32 kind, bind;
			u32 rhs2 = parse_orelse_rhs(&kind, &bind);
			u32 rec = extra.n; xput(kind); xput(bind); xput(rhs2);
			lhs = mk(N_ORELSE, t, lhs, rec);
			continue;
		}
		u32 rhs2 = parse_unary();
		lhs = mkf(N_BIN, t, lhs, rhs2, 0, k);
	}
	REDUCE_TO(1);
#undef REDUCE_TO
#undef PUSH
	return lhs;
}

/* an operand, or a chain of operators of one tier, flat and left to right: the common case. Anything else
   goes to parse_expr_mixed the moment it shows. */
static inline __attribute__((always_inline)) u32 parse_expr_in(void) {
	u32 start = P, lhs = parse_unary();
	int k = cur();
	int c = op_class[k];
	if (!c) return lhs;
	if (c > 6) return parse_expr_mixed(lhs, start, NONE, 0, 0, NONE, NONE);
	int n_ops = 0;
	for (;;) {
		u32 t = adv();
		if (c == 3 && n_ops) error_at(t, "comparison chains are not allowed, use parentheses");
		u32 rstart = P, rhs = parse_unary();
		int k2 = cur();
		int c2 = op_class[k2];
		if (c2 == c) { lhs = mkf(N_BIN, t, lhs, rhs, 0, k); n_ops++; k = k2; continue; }
		if (!c2) return mkf(N_BIN, t, lhs, rhs, 0, k);
		return parse_expr_mixed(lhs, start, t, k, c, rhs, rstart);
	}
}
static u32 parse_expr(void) { return parse_expr_in(); }

/* not a == b: the rest of the chain is parsed, then reported with both readings; the chain comes back as the
   operand, which is fine for a program that has an error */
static COLD u32 not_chain(u32 t, u32 e) {
	u32 op = P;
	u32 r = parse_expr_mixed(e, t, NONE, 0, 0, NONE, NONE);
	not_needs_parens(t, op);
	return r;
}

/* ---- statements ---- */

/* a write without set, x = v or x += v: reported, taken as set, and the checker runs in the same pass */
static COLD u32 repair_set(u32 stmt) {
	u32 t = NT(stmt), e = NA(stmt);
	int op = cur();
	u32 opt = adv();
	u32 val = parse_expr();
	Module *m = &mods.v[toks.v[t].mod];
	u32 a = toks.v[t].off, b = toks.v[P - 1].off + tok_len(P - 1);
	error_at(opt, "assignment needs set: write set %.*s", (int)(b - a), m->src + a);
	n_repaired++;
	return mkf(N_SET, t, e, val, 0, op);
}

/* after an error: to the end of the line, a block on it skipped whole */
static COLD void skip_stmt_rest(void) {
	int depth = 0;
	while (!at(T_EOF)) {
		if (at(T_LBRACE)) depth++;
		else if (at(T_RBRACE)) { if (!depth) break; depth--; }
		else if (at(T_NL) && !depth) break;
		adv();
	}
}

/* a statement ended early on a habit from another language: say what to write. 1 when it said so */
static COLD int stmt_end_hint(u32 last) {
	u32 e = (NK(last) == N_EXPRSTMT || NK(last) == N_RETURN) ? NA(last) : NONE;
	const char *w = e != NONE && NK(e) == N_IDENT ? str_of(NA(e)) : "";
	if (!strcmp(w, "match") || !strcmp(w, "switch") || !strcmp(w, "when")) {
		error_at(NT(e), "there is no %s: write if x == { 1 { ... } 2, 3 { ... } else { ... } } for values, if x as Enum.{ A { ... } B { ... } } for an enum", w);
		return 1;
	}
	if (e != NONE && at(T_LBRACE) && (NK(e) == N_CALL || NK(e) == N_DOTCALL || NK(e) == N_FIELDX)) {
		error_at(P, "a block is an argument inside the parentheses: f(x, { a, b => ... })");
		return 1;
	}
	return 0;
}

static u32 parse_block(void) {
	u32 t = expect(T_LBRACE, "{");
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		vpush(scratch, parse_stmt());
		if (!at(T_RBRACE) && !at(T_NL) && !at(T_SEMI) && !redo_as_use()) {
			u32 last = scratch.v[scratch.n - 1];
			if ((unsigned)(cur() - T_EQ) <= T_SLASHEQ - T_EQ && NK(last) == N_EXPRSTMT) { scratch.v[scratch.n - 1] = repair_set(last); skip_nl(); continue; }
			if (stmt_end_hint(last)) { }
			else if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && !strcmp(str_of(NA(NA(last))), "defer"))
				error_at(NT(last), "there is no defer: consume own values on every return; the compiler checks each path");
			else if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && !strcmp(str_of(NA(NA(last))), "const"))
				error_at(NT(last), "there is no const: write let MAX = 10");
			else if (K(P - 1) == T_PLUS && P >= 2 && K(P - 2) == T_PLUS) { skip_nl(); continue; }   /* i++ swallowed the newline after it: reported already, the next line is a statement */
			else if ((K(P - 1) == T_INT || K(P - 1) == T_FLOAT) && toks.v[P].off == toks.v[P - 1].off + tok_len(P - 1)) {   /* 0xFFu8 */
				Module *m = &mods.v[toks.v[P].mod];
				error_at(P - 1, "a literal has no type suffix: write %.*s(%.*s), or give the let its type", (int)tok_len(P), m->src + toks.v[P].off, (int)tok_len(P - 1), m->src + toks.v[P - 1].off);
			}
			else error_at(P, "expected newline after statement, found %s", tok_name(cur()));
			skip_stmt_rest();
		}
		skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 s = list_end(mark, &c);
	return mk(N_BLOCK, t, s, c);
}

/* `use` is not a keyword, so a variable may still be named use: it is `use` followed by a name at the
   start of a statement or declaration, which no other statement is */
static StrId s_use = NONE;
static int is_use_tok(u32 t) {
	if (s_use == NONE) s_use = intern_c("use");
	return K(t) == T_IDENT && TOKSTR(t) == s_use;
}
static int at_use(void) { return K(P + 1) == T_IDENT && is_use_tok(P); }
int parsed_use;
__attribute__((cold, noinline)) static u32 parse_use(void) {
	u32 t = adv();
	parsed_use = 1;
	u32 start = extra.n, n = 0;
	do { xput(expect(T_IDENT, "module name")); n++; } while (accept(T_COMMA));
	return mk(N_USE, t, start, n);
}

static u32 parse_then_body(void) {
	if (at(T_LBRACE)) return parse_block();
	if (at(T_RETURN) || at(T_BREAK) || at(T_CONTINUE) || at(T_SET) || at(T_LET) || (at(T_DIRECTIVE) && K(P + 1) == T_SET)) return parse_stmt();
	return parse_expr();
}

/* A body written with neither { nor then, as in C: reported, and the one statement taken as the block.
   head is the first token of the if or the else, for the text of the fix. */
static COLD u32 repair_body(u32 head) {
	u32 t = P;
	u32 body = parse_then_body();
	Module *m = &mods.v[toks.v[t].mod];
	u32 a = toks.v[head].off, b = toks.v[t - 1].off + tok_len(t - 1), c = toks.v[P - 1].off + tok_len(P - 1);
	if (K(head) == T_ELSE) error_at(t, "else needs a block: write else { %.*s }", (int)(c - toks.v[t].off), m->src + toks.v[t].off);
	else error_at(t, "if needs then or a block: write %.*s then %.*s", (int)(b - a), m->src + a, (int)(c - toks.v[t].off), m->src + toks.v[t].off);
	n_repaired++;
	return body;
}
static int body_ahead(void) { return !at(T_LBRACE) && !at(T_NL) && !at(T_RBRACE) && !at(T_EOF) && !at(T_SEMI); }

/* the body of an if: a block, or then and one statement */
static inline __attribute__((always_inline)) u32 parse_if_body(u32 head, int *then_form) {
	if (accept(T_THEN)) { *then_form = 1; return parse_then_body(); }
	if (body_ahead()) return repair_body(head);
	return parse_block();
}
/* after else: another if, a block, or in the then form one statement */
static inline __attribute__((always_inline)) u32 parse_else_body(u32 head, int then_form) {
	if (at(T_IF)) return parse_if(0);
	if (then_form) return parse_then_body();
	if (body_ahead()) return repair_body(head);
	return parse_block();
}

/* the cases of if x == { ... }: each a list of literals, constants or ranges and a block, then else { } */
static COLD u32 parse_value_cases(void) {
	u32 open = expect(T_LBRACE, "{");
	u32 mark = list_begin(), ncase = 0, els = NONE;
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		if (at(T_ELSE)) {
			u32 et = adv();
			if (els != NONE) error_at(et, "a second else");
			els = parse_block();
			skip_nl(); accept(T_COMMA); skip_nl();
			continue;
		}
		if (els != NONE) error_at(P, "the else case goes last");
		u32 at_n = scratch.n, npat = 0;
		vpush(scratch, 0);
		do {
			skip_nl();
			u32 p = parse_unary();
			if (at(T_DOTDOT) || at(T_DOTDOTEQ)) { u32 rt = adv(); u32 hi = parse_unary(); p = mkf(N_BIN, rt, p, hi, 0, K(rt)); }
			vpush(scratch, p); npat++;
		} while (accept(T_COMMA));
		scratch.v[at_n] = npat;
		if (!at(T_LBRACE)) { error_at(P, "expected { after the case: 1, 2 { ... }"); while (!at(T_LBRACE) && !at(T_RBRACE) && !at(T_EOF)) adv(); }
		vpush(scratch, at(T_LBRACE) ? parse_block() : mk(N_BLOCK, P, extra.n, 0));
		ncase++;
		skip_nl(); accept(T_COMMA); skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 st = list_end(mark, &c);
	if (!ncase) error_at(open, "if x == { } needs a case: 1 { ... }");
	value_cases_seen = 1;
	return mkf(N_VSWITCH, open, st, els, 0, (int)ncase);
}

/* a name or a path of fields: read again for each case, which costs nothing and changes nothing */
static int plain_place(u32 n) {
	while (NK(n) == N_FIELDX) n = NA(n);
	return NK(n) == N_IDENT;
}
static u32 clone_place(u32 n) {
	if (NK(n) == N_FIELDX) return mk(N_FIELDX, NT(n), clone_place(NA(n)), NB(n));
	return mk(N_IDENT, NT(n), NA(n), NB(n));
}

/* the text of a case as written, to find one written twice */
static int same_case(u32 a, u32 b) {
	if (NK(a) != NK(b) || NK(a) == N_BIN) return 0;
	if (NK(a) == N_UN) return same_case(NA(a), NA(b));
	if (NK(a) != N_INT && NK(a) != N_CHAR && NK(a) != N_STR && NK(a) != N_BOOL && NK(a) != N_IDENT) return 0;
	Module *m = &mods.v[toks.v[NT(a)].mod];
	u32 la = tok_len(NT(a)), lb = tok_len(NT(b));
	return la == lb && toks.v[NT(a)].mod == toks.v[NT(b)].mod && !memcmp(m->src + toks.v[NT(a)].off, m->src + toks.v[NT(b)].off, la);
}

/* if x == { A, B { ... } C..=D { ... } else { ... } } becomes if x == A or x == B { } else if x >= C and x <= D { } else { }.
   x is read once: a value that is not a name or a field path goes into a hidden let first */
static COLD u32 lower_value_cases(u32 t, u32 scrut, u32 sw, int as_expr) {
	u32 rec = NA(sw), ncase = NX(sw), els = NB(sw);
	u32 no_else = els == NONE;
	u32 let = NONE, name = NONE, ntok = NONE;
	if (!plain_place(scrut)) {
		if (as_expr) error_at(NT(scrut), "the value is compared once per case: bind it first, let v = ...; then if v == { ... }");
		Tok t_ = {T_IDENT, 0, toks.v[NT(scrut)].mod, toks.v[NT(scrut)].off};
		vpush(toks, t_); vpush(tok_val, intern_c("#value"));
		ntok = toks.n - 1; name = TOKSTR(ntok);
		let = mk(N_LET, ntok, scrut, NONE);
	}
	#define SREF() (let != NONE ? mk(N_IDENT, ntok, name, 0) : clone_place(scrut))
	/* the conditions, and the bodies, front to back */
	u32 conds[512], bodies[512], n = 0;
	VecU32 seen = {0};
	for (u32 i = 0, at = rec; i < ncase && n < 512; i++) {
		u32 np = extra.v[at++], cond = NONE;
		for (u32 k = 0; k < np; k++) {
			u32 p = extra.v[at++], c;
			int kind = NK(p);
			if (kind == N_BIN && (NX(p) == T_DOTDOT || NX(p) == T_DOTDOTEQ)) {
				u32 lo = mkf(N_BIN, NT(p), SREF(), NA(p), 0, T_GE);
				u32 hi = mkf(N_BIN, NT(p), SREF(), NB(p), 0, NX(p) == T_DOTDOT ? T_LT : T_LE);
				c = mkf(N_BIN, NT(p), lo, hi, 0, T_AND);
			} else {
				int ok = kind == N_INT || kind == N_FLOAT || kind == N_CHAR || kind == N_STR || kind == N_BOOL || kind == N_QUAL || kind == N_TYPEREF || kind == N_FIELDX
					|| (kind == N_UN && (NK(NA(p)) == N_INT || NK(NA(p)) == N_FLOAT))
					|| (kind == N_IDENT && toks.v[NT(p)].kind == T_IDENT && !(str_of(NA(p))[0] >= 'a' && str_of(NA(p))[0] <= 'z'));
				if (!ok) error_at(NT(p), "a case is a literal, a constant or a range: compare with a variable in an if");
				for (u32 j = 0; j < seen.n; j++) if (same_case(seen.v[j], p)) { error_at(NT(p), "this case is written twice"); break; }
				vpush(seen, p);
				c = mkf(N_BIN, NT(p), SREF(), p, 0, T_EQEQ);
			}
			cond = cond == NONE ? c : mkf(N_BIN, NT(p), cond, c, 0, T_OR);
		}
		conds[n] = cond; bodies[n] = extra.v[at++]; n++;
	}
	#undef SREF
	free(seen.v);
	if (no_else) {
		/* no else: the checker, knowing x's type, sees whether the cases cover every value (true and false, every
		   variant); this panic, never reached then, stands for the else */
		u32 msg = mk(N_STR, NT(sw), intern_c("if x == { }: a value no case lists"), 0);
		u32 mark = list_begin();
		vpush(scratch, msg);
		u32 c; u32 st = list_end(mark, &c);
		u32 call = call_node(N_CALL, NT(sw), mk(N_IDENT, NT(sw), intern_c("panic"), 0), st, c, NULL, 0);
		u32 m2 = list_begin();
		vpush(scratch, mk(N_EXPRSTMT, NT(sw), call, 0));
		u32 c2; u32 st2 = list_end(m2, &c2);
		els = mk(N_BLOCK, NT(sw), st2, c2);
		u32 x = NONE;
		for (u32 i = 0; i < n && x == NONE; i++) x = conds[i];
		while (x != NONE && NK(x) == N_BIN && (NX(x) == T_OR || NX(x) == T_AND)) x = NA(x);
		if (x != NONE) { vpush(case_checks, call); vpush(case_checks, NA(x)); vpush(case_checks, rec); vpush(case_checks, ncase); }
	}
	u32 chain = els;
	for (u32 i = n; i-- > 0;) {
		if (conds[i] == NONE) continue;
		u32 r = extra.n; xput(bodies[i]); xput(chain);
		chain = mk(N_IF, i ? NT(conds[i]) : t, conds[i], r);
	}
	if (chain == NONE) chain = mk(N_BLOCK, t, extra.n, 0);
	if (let == NONE) return chain;
	u32 mark = list_begin();
	vpush(scratch, let); vpush(scratch, chain);
	u32 c; u32 st = list_end(mark, &c);
	return mk(N_BLOCK, t, st, c);
}

static u32 parse_match_arms(u32 scrut, u32 ty, int fl, u32 t) {
	expect(T_LBRACE, "{");
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		u32 at_tok = P;
		int is_else = 0;
		if (accept(T_ELSE)) is_else = 1;
		else expect_type_name("variant name");
		u32 body;
		if (at(T_LBRACE)) body = parse_block();
		else {
			if (at(T_THEN)) error_at(P, "match arms require braces; then is not allowed");
			else error_at(P, is_else ? "expected { after else" : "expected { after variant");
			body = mk(N_BLOCK, P, 0, 0);
			skip_stmt_rest();
		}
		vpush(scratch, mkf(N_ARM, at_tok, body, 0, 0, is_else));
		accept(T_COMMA);
		skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 s = list_end(mark, &c);
	u32 rec = extra.n;
	xput(ty); xput(c);
	for (u32 i = 0; i < c; i++) xput(extra.v[s + i]);
	return mkf(N_MATCH, t, scrut, rec, fl, 0);
}

static u32 parse_if(int as_expr) {
	u32 t = expect(T_IF, "if");
	if (accept(T_LET)) {
		int letmut = accept(T_MUT);
		u32 name = expect(T_IDENT, "name");
		expect(T_EQ, "=");
		int fl = 0;
		if (accept(T_OWN)) fl = F_OWN;
		u32 val = parse_expr();
		u32 guard = NONE;
		/* if let v = o and v > 1: the value is the leftmost operand of the and chain, the rest a guard that sees v */
		if (NK(val) == N_BIN && NX(val) == T_AND) {
			u32 parent = NONE, x = val;
			while (NK(NA(x)) == N_BIN && NX(NA(x)) == T_AND) { parent = x; x = NA(x); }
			u32 left = NA(x);
			if (parent == NONE) guard = NB(x); else { nodes.v[parent].a = NB(x); guard = val; }
			val = left;
		}
		int tf = 0;
		u32 then = parse_if_body(t, &tf);
		u32 els = NONE, ebind = NONE;
		if (peek_past_nl(T_ELSE)) {
			u32 et = adv();
			if (at(T_IDENT) && K(P + 1) == T_LBRACE) ebind = adv();
			els = parse_else_body(et, tf);
		}
		if (guard != NONE && ebind != NONE) error_at(ebind, "a guard after and has no error to bind: nest the if, if let x = v { if cond { ... } } else e { ... }");
		u32 rec = extra.n; xput(val); xput(then); xput(els); xput(ebind); xput(guard);
		return mkf(N_IFLET, name, rec, 0, fl | (letmut ? F_MUT : 0), 0);
	}
	int fl = 0;
	if (at(T_OWN) && K(P + 1) != T_LPAREN) { adv(); fl = F_OWN; }            /* if own x as */
	else if (at(T_MUT) && K(P + 1) == T_IDENT) { adv(); fl = F_MUT; }        /* if mut p as */
	u32 cond = parse_expr();
	if (__builtin_expect(value_cases_seen, 0)) { value_cases_seen = 0; if (NK(cond) == N_BIN && NK(NB(cond)) == N_VSWITCH) return lower_value_cases(t, NA(cond), NB(cond), as_expr); }
	if (at(T_IN)) { error_at(P, "there is no membership in: write xs.contains(value)"); adv(); parse_expr(); }
	if (accept(T_AS)) {
		u32 ty;
		if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { u32 q = TOKSTR(adv()); adv(); ty = parse_type_name(q, 0); }
		else ty = parse_type_name(NONE, 0);
		if (at(T_DOT) && K(P + 1) == T_LBRACE) { adv(); return parse_match_arms(cond, ty, fl, t); }
		u32 guard = NONE;   /* if s as Shape.Circle and s.value > 1.0: the guard sees s narrowed */
		if (accept(T_AND)) {
			guard = parse_expr();
			if (fl == F_OWN) error_at(t, "if own x as V takes no guard: nest the if inside the arm");
		}
		int tf = 0;
		u32 then = parse_if_body(t, &tf);
		u32 els = NONE;
		if (peek_past_nl(T_ELSE)) { u32 et = adv(); els = parse_else_body(et, tf); }
		u32 rec = extra.n; xput(ty); xput(then); xput(els); xput(guard);
		return mkf(N_IFAS, t, cond, rec, fl, 0);
	}
	if (fl) error_at(t, "%s here needs `as`", fl == F_OWN ? "own" : "mut");
	int tf = 0;
	u32 then = parse_if_body(t, &tf), els = NONE;
	if (peek_past_nl(T_ELSE)) { u32 et = adv(); els = parse_else_body(et, tf); }
	u32 rec = extra.n; xput(then); xput(els);
	return mk(N_IF, t, cond, rec);
}

static u32 parse_label_target(void) {
	if (at(T_IDENT)) return TOKSTR(adv());
	return NONE;
}

static u32 parse_loopish(StrId label) {
	u32 t = P;
	if (accept(T_LOOP)) { u32 b = parse_block(); return mk(N_LOOP, t, b, label); }
	if (accept(T_WHILE)) {
		if (at(T_LET)) {
			error_at(P, "there is no while let: write loop { let x = ... orelse break ... }");
			parse_stmt(); u32 b = parse_block();
			return mk(N_LOOP, t, b, label);
		}
		u32 c = parse_expr(); u32 b = parse_block(); u32 rec = extra.n; xput(b); xput(label); return mk(N_WHILE, t, c, rec);
	}
	if (accept(T_FOR)) {
		u32 vars[8]; u32 nv = 0;
		int paren = at(T_LPAREN);
		if (paren) { error_at(P, "a for takes its variables bare: write for i, x in xs"); adv(); }
		do { accept(T_OWN); u32 m = accept(T_MUT) ? MUT_BIT : 0; u32 v = expect(T_IDENT, "loop variable"); if (nv < MAX_FOR_VARS) vars[nv++] = v | m; else error_at(v, "more than %u loop variables is not supported", MAX_FOR_VARS); } while (accept(T_COMMA));
		if (paren) accept(T_RPAREN);
		expect(T_IN, "in");
		u32 it = parse_expr();
		u32 b = parse_block();
		u32 rec = extra.n;
		xput(nv); for (u32 i = 0; i < nv; i++) xput(vars[i]);
		xput(it); xput(b); xput(label);
		return mk(N_FOR, t, rec, 0);
	}
	error_at(P, "expected loop, while or for after a label");
	return mk(N_BLOCK, t, 0, 0);
}

/* A block statement `use a` first parses as the expression `use`, then trips over `a`: only there, off
   the path of every other statement, is it taken apart again. Returns 1 when it was a use. */
__attribute__((cold, noinline)) static int redo_as_use(void) {
	u32 last = scratch.v[scratch.n - 1];
	if (!at(T_IDENT) || !is_use_tok(P - 1)) return 0;
	if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && NT(last) == P - 1) {
		P = NT(last);
		scratch.v[scratch.n - 1] = parse_use();
		return 1;
	}
	error_at(P - 1, "use goes in a block, it lasts to the end of the block");
	return 0;
}

static u32 parse_stmt(void) {
	u32 t = P;
	switch (cur()) {
	case T_LET: {
		adv();
		int fl = accept(T_MUT) ? F_MUT : accept(T_OWN) ? F_OWN : 0;
		if (at(T_MUT) || at(T_OWN)) { error_at(P, "let takes mut or own, not both: an own binding is already writable"); adv(); }
		u32 name = expect_value_name();
		u32 ty = NONE;
		if (accept(T_COLON)) ty = parse_type();
		if (ty != NONE && (at(T_NL) || at(T_SEMI))) {
			error_at(P, "a let needs a value: let x: T = ..., there are no uninitialised variables");
			return mkf(N_LET, name, mk(N_BOOL, P, 0, 0), ty, fl, 0);
		}
		expect(T_EQ, "=");
		u32 init = parse_expr();
		return mkf(N_LET, name, init, ty, fl, 0);
	}
	case T_DIRECTIVE:   /* #unsafe set g = v: a write to a global let mut */
		if (K(P + 1) != T_SET || strcmp(str_of(TOKSTR(P)), "#unsafe")) break;
		adv(); {
		u32 s = parse_stmt();
		if (s != NONE && NK(s) == N_SET) nodes.v[s].flags |= F_UNSAFEFN;
		return s;
	}
	case T_SET: {
		adv();
		u32 place = parse_unary();
		int op = cur();
		if (op != T_EQ && op != T_PLUSEQ && op != T_MINUSEQ && op != T_STAREQ && op != T_SLASHEQ) { error_at(P, "expected = after set target"); op = T_EQ; }
		else adv();
		u32 val = parse_expr();
		return mkf(N_SET, t, place, val, 0, op);
	}
	case T_IF: return parse_if(0);
	case T_LOOP: case T_WHILE: case T_FOR: return parse_loopish(NONE);
	case T_ARENA: adv(); return mk(N_ARENA, t, parse_block(), 0);
	case T_BREAK: adv(); return mk(N_BREAK, t, 0, parse_label_target());
	case T_CONTINUE: adv(); return mk(N_CONTINUE, t, 0, parse_label_target());
	case T_RETURN: {
		adv();
		u32 v = NONE;
		if (!at(T_NL) && !at(T_RBRACE) && !at(T_SEMI) && !at(T_ELSE) && !at(T_COMMA)) v = parse_expr();
		return mk(N_RETURN, t, v, 0);
	}
	case T_LBRACE: return parse_block();
	case T_IDENT:
		if (K(P + 1) == T_COLON && (K(P + 2) == T_LOOP || K(P + 2) == T_WHILE || K(P + 2) == T_FOR)) {
			StrId l = TOKSTR(adv()); adv();
			return parse_loopish(l);
		}
		break;
	}
	u32 e = parse_expr();
	return mk(N_EXPRSTMT, t, e, 0);
}

/* ---- declarations ---- */

/* (decl node, type parameter record [n, StrId...], first token) for each generic declaration */
static VecU32 generics;
static void push_generic(u32 node, u32 tp, u32 first) {
	assert(!generics.n || generics.v[generics.n - 3] < node);
	vpush(generics, node); vpush(generics, tp); vpush(generics, first);
}

/* the decl nodes come in increasing order (a node is made after its body, and nodes only grow): binary search */
int generic_params(u32 decl_node, u32 *rec, u32 *first_tok) {
	u32 lo = 0, hi = generics.n / 3;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;
		if (generics.v[mid * 3] < decl_node) lo = mid + 1; else hi = mid;
	}
	if (lo < generics.n / 3 && generics.v[lo * 3] == decl_node) { *rec = generics.v[lo * 3 + 1]; *first_tok = generics.v[lo * 3 + 2]; return 1; }
	return 0;
}

/* [T, U] after a declaration's name; NONE when there is none */
static u32 parse_tparams(void) {
	if (!at(T_LBRACK)) return NONE;
	adv();
	u32 names[16]; u32 n = 0;
	while (!at(T_RBRACK) && !at(T_EOF)) {
		u32 t = expect(T_TIDENT, "a type parameter, like T");
		for (u32 k = 0; k < n; k++) if (names[k] == TOKSTR(t)) error_at(t, "type parameter %s given twice", str_of(TOKSTR(t)));
		if (n < MAX_TYPE_ARGS) names[n++] = TOKSTR(t); else error_at(t, "more than %u type parameters is not supported", MAX_TYPE_ARGS);
		if (!accept(T_COMMA)) break;
	}
	expect(T_RBRACK, "]");
	if (!n) error_at(P, "[] needs at least one type parameter");
	u32 rec = extra.n; xput(n); for (u32 k = 0; k < n; k++) xput(names[k]);
	return rec;
}

/* Bad(line: int) and Bad(int), from Rust and Swift: reported with the form to write, and taken as it */
static COLD u32 paren_variant(u32 vn) {
	const char *nm = str_of(TOKSTR(vn));
	u32 close = P; int depth = 0;   /* the ) of this list, for the text inside */
	for (; K(close) != T_EOF && K(close) != T_NL; close++) { if (K(close) == T_LPAREN) depth++; else if (K(close) == T_RPAREN && --depth == 0) break; }
	Module *m = &mods.v[toks.v[P].mod];
	u32 from = toks.v[P].off + 1, to = K(close) == T_RPAREN ? toks.v[close].off : from;
	int len = (int)(to - from); const char *in = m->src + from;
	if (K(P + 1) == T_IDENT && K(P + 2) == T_COLON) {
		error_at(P, "a variant's fields go in braces: write %s { %.*s }", nm, len, in);
		u32 s, c; parse_fields_in(&s, &c, 0, T_LPAREN, T_RPAREN);
		return mkf(N_VARIANT, vn, NONE, s, F_HASFIELDS, c);
	}
	error_at(P, "a variant with one value is written %s: %.*s, and read as .value; several values are named fields, %s { a: A, b: B }", nm, len, in, nm);
	adv();
	u32 ty = parse_type();
	while (!at(T_RPAREN) && !at(T_NL) && !at(T_EOF)) adv();
	accept(T_RPAREN);
	return mk(N_VARIANT, vn, ty, NONE);
}

static u32 parse_decl(void) {
	u32 decl_first = P;
	int fl = 0;
	u32 link = NONE;
	int packed = 0, unsafefn = 0, builtinfn = 0;
	for (;;) {
		if (at(T_DIRECTIVE)) {
			const char *d = str_of(TOKSTR(P));
			if (!strcmp(d, "#unsafe")) { adv(); unsafefn = 1; continue; }
			if (!strcmp(d, "#builtin")) { adv(); builtinfn = 1; continue; }
			if (!strcmp(d, "#packed")) { adv(); packed = 1; continue; }
			if (!strcmp(d, "#link")) { adv(); expect(T_LPAREN, "("); link = TOKSTR(expect(T_STR, "string")); expect(T_RPAREN, ")"); continue; }
			if (!strcmp(d, "#library") || !strcmp(d, "#framework") || !strcmp(d, "#c_source")) {
				/* #library("SDL2", windows = "SDL2.lib", only = macos): a name, then per-platform overrides */
				int fw = d[1] == 'f' ? 1 : d[1] == 'c' ? 2 : 0;
				u32 t = adv(); expect(T_LPAREN, "(");
				u32 s = expect(T_STR, fw == 2 ? "a C file path" : "library name");
				u32 kv[32]; u32 nkv = 0;
				while (accept(T_COMMA)) {
					u32 key = expect(T_IDENT, fw == 2 ? "include, define or only" : "linux, macos, windows or only");
					expect(T_EQ, "=");
					u32 val = at(T_STR) || at(T_IDENT) ? adv() : expect(T_STR, "a library name");
					const char *k = str_of(TOKSTR(key));
					if (fw == 2 && strcmp(k, "include") && strcmp(k, "define") && strcmp(k, "only"))
						error_at(key, "unknown key %s: use include, define or only", k);
					else if (fw != 2 && strcmp(k, "linux") && strcmp(k, "macos") && strcmp(k, "windows") && strcmp(k, "only"))
						error_at(key, "unknown key %s: use linux, macos, windows or only", k);
					if (!strcmp(k, "only") && K(val) != T_IDENT) error_at(val, "only takes a platform name: only = macos");
					if (strcmp(k, "only") && K(val) != T_STR) error_at(val, "%s takes a library name in quotes", k);
					if (nkv < 30) { kv[nkv++] = TOKSTR(key); kv[nkv++] = TOKSTR(val); }
				}
				expect(T_RPAREN, ")");
				u32 rec = extra.n; xput(nkv / 2); for (u32 i = 0; i < nkv; i++) xput(kv[i]);
				return mkf(N_LIBRARY, t, TOKSTR(s), rec, 0, fw);
			}
		}
		if (accept(T_PUB)) { fl |= F_PUB; continue; }
		break;
	}
	if (at(T_OWN) && (K(P + 1) == T_STRUCT || K(P + 1) == T_UNION || K(P + 1) == T_ERROR)) { adv(); fl |= F_OWN; }
	u32 t = P;
	if (unsafefn && !at(T_FN) && !at(T_LET)) error_at(P, "#unsafe before a declaration marks a fn or a global let mut: #unsafe fn name(...)");
	if (builtinfn && !at(T_FN) && !at(T_STRUCT)) error_at(P, "#builtin before a declaration marks a fn or a struct: #builtin fn name(...)");
	switch (cur()) {
	case T_FN: {
		adv();
		if (at(T_LPAREN) || (at(T_TIDENT) && K(P + 1) == T_DOT)) {
			error_at(P, "there are no method declarations: write fn sum(p: Point) and call p.sum()");
			skip_stmt_rest(); return NONE;
		}
		u32 name = expect(T_IDENT, "function name");
		u32 tp = parse_tparams();
		builtin_sig = builtinfn;
		saw_block_type = 0;
		u32 np; u32 ps = parse_params(&np, 1, MAX_PARAMS);
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		builtin_sig = 0;
		u32 body = NONE, lazy = NONE;
		if (builtinfn) { }   /* a #builtin fn has no body: the compiler supplies it */
		else if (parse_lazy_std && mods.v[mod_id].is_std && at(T_LBRACE) && (lazy = skip_body()) != NONE) { }
		else body = parse_block();
		u32 rec = extra.n; xput(ps); xput(np); xput(ret); xput(body); xput(lazy);
		u32 fnode = mkf(N_FN, name, rec, 0, fl | (unsafefn ? F_UNSAFEFN : 0), builtinfn);
		if (tp != NONE) push_generic(fnode, tp, decl_first);
		return fnode;
	}
	case T_STRUCT: {
		adv();
		u32 name = expect_type_name("struct name");
		u32 tp = parse_tparams();
		u32 s = 0, c = 0;
		if (builtinfn) { if (at(T_LBRACE)) { error_at(P, "a #builtin struct has no fields: the compiler supplies the layout"); u32 fs, fc; parse_fields(&fs, &fc, 1); } }
		else parse_fields(&s, &c, 1);
		u32 node = mkf(N_STRUCT, name, s, c, fl | (packed ? F_PACKED : 0), builtinfn);
		if (tp != NONE) push_generic(node, tp, decl_first);
		return node;
	}
	case T_UNION: {
		adv();
		u32 name = expect_type_name("enum name");
		u32 utp = parse_tparams();
		expect(T_LBRACE, "{");
		u32 mark = list_begin();
		skip_nl();
		while (!at(T_RBRACE) && !at(T_EOF)) {
			u32 before = P;
			u32 vn = expect_type_name("variant name");
			if (P == before) {   /* not a name: skip the item, or the loop never ends */
				while (!at(T_COMMA) && !at(T_NL) && !at(T_RBRACE) && !at(T_EOF)) adv();
				accept(T_COMMA); skip_nl(); continue;
			}
			u32 v;
			if (at(T_EQ)) { error_at(P, "a variant carries no value: write %s; int(x) gives the tag", str_of(TOKSTR(vn))); adv(); parse_expr(); }
			if (accept(T_COLON)) v = mk(N_VARIANT, vn, parse_type(), NONE);
			else if (at(T_LBRACE)) { u32 s, c; parse_fields(&s, &c, 0); v = mkf(N_VARIANT, vn, NONE, s, F_HASFIELDS, c); }
			else if (at(T_LPAREN)) v = paren_variant(vn);
			else v = mk(N_VARIANT, vn, NONE, NONE);
			vpush(scratch, v);
			accept(T_COMMA);
			skip_nl();
		}
		expect(T_RBRACE, "}");
		u32 c; u32 s = list_end(mark, &c);
		u32 node = mkf(N_UNION, name, s, c, fl, 0);
		if (utp != NONE) push_generic(node, utp, decl_first);
		return node;
	}
	case T_ERROR: {
		adv();
		u32 name = expect_type_name("error name");
		if (accept(T_EQ)) {
			u32 mark = list_begin();
			do {
				if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { u32 q = TOKSTR(adv()); adv(); vpush(scratch, parse_type_name(q, 0)); }
				else vpush(scratch, parse_type_name(NONE, 0));
			} while (accept(T_PIPE));
			u32 c; u32 s = list_end(mark, &c);
			return mkf(N_ERRSET, name, s, c, fl, 0);
		}
		u32 s = 0, c = 0;
		if (at(T_LBRACE)) parse_fields(&s, &c, 0);
		return mkf(N_ERROR, name, s, c, fl, 0);
	}
	case T_LET: {   /* a global: let x = v, #unsafe let mut x = v */
		adv();
		int m = accept(T_MUT) ? F_MUT : 0;
		if (m && !unsafefn) error_at(t, "a global that changes is marked: write #unsafe let mut");
		if (!m && unsafefn) error_at(t, "#unsafe marks a global let mut, and this let does not change");
		if (m) m |= F_UNSAFEFN;
		u32 name = expect_value_name();
		u32 ty = NONE;
		if (accept(T_COLON)) ty = parse_type();
		expect(T_EQ, "=");
		u32 init = parse_expr();
		return mkf(N_STATIC, name, init, ty, fl | m, 0);
	}
	case T_EXTERN: {
		adv();
		expect(T_FN, "fn");
		u32 name = expect(T_IDENT, "function name");
		u32 np; u32 ps = parse_params(&np, 0, MAX_PARAMS);
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		u32 rec = extra.n; xput(ps); xput(np); xput(ret); xput(link);
		return mkf(N_EXTERN, name, rec, 0, fl, 0);
	}
	case T_IMPORT: {
		adv();
		u32 path = expect(T_STR, "import path");
		u32 alias = NONE;
		if (accept(T_AS)) alias = TOKSTR(expect(T_IDENT, "module name"));
		return mk(N_IMPORT, path, TOKSTR(path), alias);
	}
	}
	(void)t;
	if (at(T_IDENT) && at_use()) {
		if (fl & F_PUB) error_at(t, "use is never pub: it brings names into this module, it does not export them");
		return parse_use();
	}
	if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "static") && K(P + 1) == T_IDENT)
		error_at(P, "static is gone: a global is let x = v, or #unsafe let mut x = v when it changes");
	else if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "impl") && K(P + 1) == T_TIDENT)
		error_at(P, "there are no impl blocks: write the functions at the top level, x.f() finds them by the type of x");
	else if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "union")) error_at(P, "there is no union: write enum Color { Red, Green }");
	else if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "const")) error_at(P, "there is no const: write let MAX = 10");
	else if (at(T_IDENT) && (!strcmp(str_of(TOKSTR(P)), "interface") || !strcmp(str_of(TOKSTR(P)), "trait")))
		error_at(P, "there are no %ss: an enum with a variant per kind, or a struct with *fn fields", str_of(TOKSTR(P)));
	else error_at(P, "expected a declaration, found %s", tok_name(cur()));
	skip_stmt_rest();
	return NONE;
}

/* parses one declaration again from its first token, for an instantiation */
u32 reparse_decl(u32 first_tok) {
	u32 save_p = P, save_mod = mod_id;
	P = first_tok;
	mod_id = toks.v[first_tok].mod;
	u32 n = parse_decl();
	P = save_p; mod_id = save_mod;
	return n;
}

/* Lazy std: the body at P is skipped, brace for brace, and its first token returned, NONE when it holds a use
   (which must be declared before checking) so it is parsed now. A #block parameter also keeps a body eager: the
   signature of each call wants to know whether the block runs in a loop. */
static int is_use_tok(u32 t);
static u32 skip_body(void) {
	u32 start = P, depth = 0;
	do {
		int k = cur();
		if (k == T_LBRACE) depth++;
		else if (k == T_RBRACE) depth--;
		else if (k == T_IDENT && is_use_tok(P) && K(P + 1) == T_IDENT) { P = start; return NONE; }
		else if (k == T_EOF) break;
		adv();
	} while (depth);
	return start;
}

/* the checker: the body skipped at tok, parsed now in its own module; the parser's place is kept */
u32 parse_lazy_body(u32 tok) {
	u32 save_p = P, save_mod = mod_id;
	mod_id = toks.v[tok].mod;
	if (K(tok) == T_LBRACE && tok_val.v[tok] == 1) tok = lex_lazy_body(tok);   /* the lexer skipped its bytes too */
	P = tok;
	u32 b = parse_block();
	P = save_p; mod_id = save_mod;
	return b;
}

u32 parse_module(u32 mi) {
	mod_id = mi;
	P = mods.v[mi].tok_first;
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_EOF)) {
		u32 d = parse_decl();
		if (d != NONE) vpush(scratch, d);
		if (!at(T_NL) && !at(T_EOF) && !at(T_SEMI)) { error_at(P, "expected newline after declaration, found %s", tok_name(cur())); while (!at(T_NL) && !at(T_EOF)) adv(); }
		skip_nl();
	}
	u32 c; u32 s = list_end(mark, &c);
	return mods.v[mi].root = mk(N_LIST, mods.v[mi].tok_first, s, c);
}

void parse_reset(void) {
	nodes.n = 0; extra.n = 0; scratch.n = 0; generics.n = 0; case_checks.n = 0;
	P = 0; mod_id = 0; no_fill_args = 0; builtin_sig = 0; parse_no_embed = 0; parsed_use = 0;
}
/* the library formats a buffer between queries: what it parses is taken back off */
void parse_marks(u32 *nn, u32 *ne, u32 *ng) { *nn = nodes.n; *ne = extra.n; *ng = generics.n; }
void parse_truncate(u32 nn, u32 ne, u32 ng) {
	nodes.n = nn; extra.n = ne; generics.n = ng; parse_no_embed = 0;
	while (case_checks.n >= 4 && case_checks.v[case_checks.n - 4] >= nn) case_checks.n -= 4;
}
