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

static void layout_role(u32 token, enum LayoutRole role) {
	Module *m = &mods.v[mod_id];
	if (UNLIKELY(m->layout != NULL)) m->layout[token - m->tok_first].role = (u8)role;
}

static void layout_end(u32 first) {
	Module *m = &mods.v[mod_id];
	if (UNLIKELY(m->layout != NULL)) m->layout[first - m->tok_first].value_end = P;
}

static void layout_form(u32 first, u32 node) {
	Module *m = &mods.v[mod_id];
	if (UNLIKELY(m->layout != NULL) && node != NONE) {
		LayoutToken *token = &m->layout[first - m->tok_first];
		/* The lowering of a value switch can replace an if with a block. */
		token->form = 1 + (toks.v[first].kind == T_IF ? N_IF : NK(node));
		token->end = P;
	}
}

/* ---- tokens and nodes ---- */

#define K(i) (toks.v[i].kind)
static int cur(void) { return K(P); }
static int at(int k) { return K(P) == k; }
static u32 adv(void) { u32 t = P; if (K(P) != T_EOF) P++; return t; }
static int accept(int k) { if (at(k)) { adv(); return 1; } return 0; }
/* nesting past MAX_NEST levels is one error, not a parser stack overflow. Brackets are counted by the lexer, which
   ends the file's tokens there; what nests with no bracket (- - x, ????T, then if) is counted here. Either way the
   rest of the file is skipped and nothing more is reported: the frames unwinding at the end miss no ) or }.
   An else if chain is not nesting: parse_if loops over it, so it has no limit here */
static int nest_depth, nest_bailed;
static COLD NOINLINE int nest_bail(void) {
	if (!nest_bailed) error_at(P, "nesting deeper than %d levels is not supported: split it into functions or locals", MAX_NEST);
	nest_bailed = 1;
	while (K(P) != T_EOF) P++;
	return 1;
}
static ALWAYS_INLINE int nest_enter(void) { return UNLIKELY(++nest_depth > MAX_NEST) ? nest_bail() : 0; }

static u32 expect(int k, const char *what) {
	if (!at(k)) {
		if (nest_bailed) return P;
		error_at(P, "expected %s, found %s", what ? what : tok_name(k), tok_name(cur()));
		if (k == T_IDENT && (at(T_NONE) || at(T_TRUE) || at(T_FALSE))) return adv();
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

/* ---- a declared name of one or two letters says nothing about the value ---- */

enum { NAME_PLAIN, NAME_LOOP, NAME_FIELD, NAME_GLOBAL, NAME_API, NAME_PARAM, NAME_FN };
static int c_names;     /* inside an extern fn: the names are C's */
static int short_name_ok(const char *s, int where) {
	static const char *const ok[] = {"x", "y", "z", "w", "h", "dx", "dy", "dz", "dw", "dh", "cx", "cy", "lo", "hi", "_", "PI",
		"dt", "uv", "ip", "tx", "rx", "KB", "MB", "GB", "ms", "us", "fg", "bg", 0};   /* units and fixed pairs */
	static const char *const words[] = {"at", "id", "ok", "ui", "io", "fd", "db", "gl", "os", "fs", 0};   /* words in their own right, in either case: os, OS */
	for (int i = 0; ok[i]; i++) if (!strcmp(s, ok[i])) return 1;
	char low[3] = {0};
	for (int i = 0; s[i] && i < 2; i++) low[i] = s[i] >= 'A' && s[i] <= 'Z' ? (char)(s[i] - 'A' + 'a') : s[i];
	for (int i = 0; words[i]; i++) if (!strcmp(low, words[i])) return 1;
	if (where == NAME_LOOP && !s[1] && (s[0] == 'i' || s[0] == 'j' || s[0] == 'k')) return 1;
	if (where != NAME_LOOP && !s[1] && strchr("rgba", s[0])) return 1;   /* a color's channels, as fields or a constructor's parameters */
	return s[1] >= '0' && s[1] <= '9' && strchr("xyzwhpva", s[0]) != NULL;   /* x0, y1: the ends of a span */
}
typedef struct { u32 tok; const char *what; } ShortName;
static VEC(ShortName) short_locals;
static int function_statements, checking_names, repeated_decl;

static void warn_short(u32 t, const char *what) {
	const char *s = str_of(TOKSTR(t));
	warn_at(t, "the %s %s is too short to say anything: name it for what it is or what it is for, like node, child_count, frame_alloc%s", what, s,
		!s[1] && strchr("ijk", s[0]) ? " (i, j, k count a loop, nothing else)" : "");
}
static void finish_names(void) {
	if (function_statements > 20)
		for (u32 i = 0; i < short_locals.n; i++) warn_short(short_locals.v[i].tok, short_locals.v[i].what);
	short_locals.n = 0; checking_names = 0; function_statements = 0;
}
static u32 said_name(u32 t, const char *what, int where) {
	static int off = -1;
	if (off < 0) { const char *e = getenv("POMAR_SHORT_NAMES"); off = e && !strcmp(e, "off"); }
	if (off || repeated_decl || K(t) != T_IDENT || c_names || mods.v[toks.v[t].mod].quiet_lints) return t;
	if (mods.v[mod_id].c_binding && (where == NAME_FIELD || where == NAME_GLOBAL)) return t;
	const char *s = str_of(TOKSTR(t));
	size_t len = strlen(s);
	if (len > 1 && s[len - 1] == '_')
		warn_at(t, "the %s %s ends in _ to dodge a taken name: name it for what it is or what it is for", what, s);
	else if (where != NAME_FN && where != NAME_PARAM && len <= 2 && !short_name_ok(s, where)) {
		if (where == NAME_FIELD || where == NAME_GLOBAL || where == NAME_API) warn_short(t, what);
		else if (checking_names) { ShortName pending = {t, what}; vpush(short_locals, pending); }
	}
	return t;
}

static void skip_nl(void) { while (at(T_NL) || at(T_SEMI)) adv(); }
/* `else` may start the next line. else => is the else arm of the match around the if, not its else. */
static int peek_past_nl(int k) {
	u32 q = P;
	while (K(q) == T_NL) q++;
	if (K(q) == k && K(q + 1) != T_FATARROW) { P = q; return 1; }
	return 0;
}

/* inlined at every call: the node is built in registers and stored once (0.8% of a check's instructions) */
static ALWAYS_INLINE u32 mk(int kind, u32 tok, u32 a, u32 b) {
	Node n = {(u8)kind, 0, 0, tok, a, b};
	vpush(nodes, n);
	return nodes.n - 1;
}
static u32 mkf(int kind, u32 tok, u32 a, u32 b, int flags, int aux) {
	Node n = {(u8)kind, (u8)flags, (u16)aux, tok, a, b};
	vpush(nodes, n);
	return nodes.n - 1;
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
static u32 parse_type_arg(void);
static int is_bit(StrId s);
/* in a type, at a mutability parameter's name that is a mark, []m T or *m T, and not the start of a path m::T */
static int type_bit_mark_at(u32 token) { return K(token) == T_IDENT && is_bit(TOKSTR(token)) && K(token + 1) != T_COLONCOLON; }
/* at a mutability parameter's name: does what follows make it a mark, &m x or m x, rather than a value m? */
static int bit_mark_follows(u32 token) { int k = K(token + 1); return k == T_IDENT || k == T_TIDENT || k == T_DIRECTIVE; }
static u32 parse_expr(void);
static u32 call_node(int kind, u32 tok, u32 callee, u32 args_start, u32 argc, const u32 *targs, u32 ntargs);
static u32 parse_block(void);
static u32 skip_body(int stop_at_use);
static u32 parse_stmt(void);
static int redo_as_use(void);
static u32 parse_unary(void);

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
int binary_tier(int kind) { return op_class[kind] <= OP_BIT ? op_class[kind] : 0; }
static u32 parse_match_arms(u32 scrut, u32 ty, int fl, u32 t);
static u32 if_cond_start = NONE;   /* the first token of the if condition being parsed: only there may as T.{ follow */

/* ---- fields and parameters ---- */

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
		u32 name = said_name(expect(T_IDENT, "field name"), "field", NAME_FIELD);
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
/* [pub] name: type pairs inside { }, separated by , or newlines. Only a struct declaration's
   fields can be pub (the rest are always public). */
static void parse_fields(u32 *start, u32 *count, int allow_pub) { parse_fields_in(start, count, allow_pub, T_LBRACE, T_RBRACE); }

/* fixed limits the compiler keeps small buffers for; past them is an error, never a silent cut */
#define MAX_PARAMS 64
#define MAX_BLOCK_PARAMS 16
#define MAX_FOR_VARS 8
#define MAX_TYPE_ARGS 16
#define MAX_VALUE_CASES 4096
static void over_limit(u32 tok, u32 n, u32 max, const char *what) {
	if (n == max + 1) error_at(tok, "more than %u %s is not supported", max, what);
}

/* max: MAX_PARAMS for functions, MAX_BLOCK_PARAMS for a #block type */
static u32 parse_params(u32 *count, int allow_default, u32 max, int public_params) {
	expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		u32 mt = P;
		int fl = accept(T_OWN) ? F_OWN : accept(T_MUT) ? F_MUT : 0;
		if (fl == F_MUT && max != MAX_PARAMS) error_at(mt, "a #block parameter cannot be mut: write { mut x => ... } at the block");
		if (fl && (at(T_OWN) || at(T_MUT))) { error_at(P, "a parameter is own or mut, not both"); adv(); }
		u32 name = said_name(expect(T_IDENT, "parameter name"), "parameter", public_params ? NAME_API : NAME_PARAM);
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

/* ---- types ---- */

/* [N]T: a count that is one integer literal, ALL_CAPS name, mod::ALL_CAPS or #enum_count(T), then ] */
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
	if (K(p) == T_DIRECTIVE && !strcmp(str_of(TOKSTR(p)), "#enum_count") && K(p + 1) == T_LPAREN) {
		u32 q = p + 2;
		for (int depth = 1; K(q) != T_EOF; q++) {
			if (K(q) == T_LPAREN) depth++;
			else if (K(q) == T_RPAREN && --depth == 0) break;
		}
		return K(q) == T_RPAREN && K(q + 1) == T_RBRACK ? q + 1 - p : 0;
	}
	return 0;
}
/* in an expression, [N] starts a fixed-array type only when a type follows */
static int fixed_type_in_expr(u32 token) {
	u32 c = K(token) == T_LBRACK ? fixed_count_at(token + 1) : 0;
	if (!c) return 0;
	u32 q = token + c + 2;
	int k = K(q);
	return is_numeric_kw(k) || k == T_TIDENT || k == T_LBRACK || k == T_STAR || k == T_QUESTION ||
		(k == T_IDENT && K(q + 1) == T_COLONCOLON);   /* [N]mod::T */
}
static int type_args_then_call_at(u32 lp);
static int no_fill_args;   /* parsing the element type of [N]T(fill = x): the ( is not type arguments */
/* in the element type of [N]T[a, b] or [N]T(fill = x): the [ at lb holds type arguments only when the literal's own ( or [ follows its ] */
static int targs_before_lit(u32 lb) {
	int depth = 0;
	for (u32 q = lb; K(q) != T_EOF; q++) {
		int k = K(q);
		if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE) depth++;
		else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) { if (--depth == 0) return K(q + 1) == T_LBRACK || K(q + 1) == T_LPAREN; }
	}
	return 0;
}

/* Camel { . Camel } [ ( type, ... ) ]; qualifier already consumed */
static u32 parse_type_name(u32 qual, int with_args) {
	u32 first = expect(T_TIDENT, "type name");
	u32 mark = list_begin();
	vpush(scratch, TOKSTR(first));
	while (at(T_DOT) && K(P + 1) == T_TIDENT) { adv(); vpush(scratch, TOKSTR(adv())); }
	u32 nnames = scratch.n - mark;   /* the names stay on scratch, under the lists of the arguments, until the record is written */
	u32 args[MAX_TYPE_ARGS]; u32 nargs = 0;
	/* Box(T), the form before brackets: always in a type, and in an expression when it reads Box(Ship).of(8) */
	if (with_args && at(T_LPAREN) && !no_fill_args && (with_args == 1 || type_args_then_call_at(P))) {
		error_at(P, "type arguments go in brackets: %s[...]", str_of(TOKSTR(first)));
		int depth = 0;
		do { if (at(T_LPAREN)) depth++; else if (at(T_RPAREN)) depth--; adv(); } while (depth > 0 && !at(T_EOF) && !at(T_NL));
	}
	if (with_args && at(T_LBRACK) && (!no_fill_args || targs_before_lit(P))) {
		layout_role(P, LAYOUT_TYPE_ARGUMENTS);
		int save = no_fill_args; no_fill_args = 0;
		adv();
		while (!at(T_RBRACK) && !at(T_EOF)) {
			u32 tk = P;
			u32 t = parse_type_arg();
			if (nargs < MAX_TYPE_ARGS) args[nargs++] = t;
			else { nargs++; over_limit(tk, nargs, MAX_TYPE_ARGS, "type arguments"); }
			if (!accept(T_COMMA)) break;
		}
		expect(T_RBRACK, "]");
		no_fill_args = save;
	}
	u32 kept_args = nargs < MAX_TYPE_ARGS ? nargs : MAX_TYPE_ARGS;
	u32 start = extra.n;
	xput(nnames);
	for (u32 i = 0; i < nnames; i++) xput(scratch.v[mark + i]);
	scratch.n = mark;
	xput(kept_args);
	for (u32 i = 0; i < kept_args; i++) xput(args[i]);
	return mk(N_TY_NAME, first, qual, start);
}

static u32 parse_type_one(void);
static u32 parse_primary(void);
static void skip_stmt_rest(void);

/* `T | E` is a value or an error; | binds looser than * and ? */
static u32 parse_type(void) {
	u32 t = P;
	u32 ok = parse_type_one();
	if (at(T_PIPE) || at(T_OR)) {
		u32 mark = list_begin();
		do {
			if (accept(T_OR)) error_at(P - 1, "a value or an error is written T | E, or Nothing | E when there is no value");
			else adv();
			u32 member = parse_type_one();
			vpush(scratch, member);
		} while (at(T_PIPE) || at(T_OR));
		u32 e = scratch.v[mark];
		if (scratch.n == mark + 1) scratch.n = mark;
		else {
			u32 count, start = list_end(mark, &count);
			e = mk(N_TY_ERRSET, NT(e), start, count);
		}
		ok = mk(N_TY_RESULT, t, ok, e);
	}
	layout_end(t);
	return ok;
}

/* set while the parameters and result of a #builtin fn are parsed: only there `...` and #any are types */
static int builtin_sig, decl_sig;

/* []T is Slice[T], []mut T is Slice[T, mut], []m T is Slice[T, m]: another spelling, the same type.
   Kept out of line so the common type path stays small. */
static u32 parse_type_one(void);
NOINLINE static u32 parse_slice(u32 t) {
	adv(); adv();
	u32 bn = NONE;
	if (accept(T_MUT)) bn = mkf(N_TY_BIT, t, NONE, 0, 0, BIT_MUT);
	else if (type_bit_mark_at(P)) { layout_role(P, LAYOUT_TYPE_PREFIX); bn = mkf(N_TY_BIT, t, TOKSTR(adv()), 0, 0, BIT_PARAM); }
	u32 el = parse_type_one();
	u32 start = extra.n;
	xput(1); xput(intern("Slice", 5)); xput(bn == NONE ? 1 : 2); xput(el);
	if (bn != NONE) xput(bn);
	return mk(N_TY_NAME, t, NONE, start);
}

/* an argument of a type list: a type, or for a mutability parameter mut, ro, or the name of one in scope */
static u32 parse_type_arg(void) {
	u32 t = P;
	int bit = BIT_MUT;
	if (!at(T_MUT)) {
		if (!at(T_IDENT) || (K(P + 1) != T_COMMA && K(P + 1) != T_RPAREN && K(P + 1) != T_RBRACK)) return parse_type();
		if (!strcmp(str_of(TOKSTR(P)), "ro")) bit = BIT_RO;
		else if (is_bit(TOKSTR(P))) bit = BIT_PARAM;
		else return parse_type();
	}
	adv();
	layout_end(t);
	return mkf(N_TY_BIT, t, bit == BIT_PARAM ? TOKSTR(t) : NONE, 0, 0, bit);
}

/* *fn(params) -> R: a pointer to a plain function. A parameter is `[mut] [name:] type`; the names are
   documentation only. */
static u32 parse_fn_type(u32 t, int m);
/* *#alloc fn, *#unsafe fn, both in either order; NONE when no mark is there */
static COLD u32 parse_marked_fn_type(u32 t, int m) {
	int fl = 0;
	while (at(T_DIRECTIVE)) {
		const char *d = str_of(TOKSTR(P));
		int f = !strcmp(d, "#alloc") ? F_ALLOCFN : !strcmp(d, "#unsafe") ? F_UNSAFEFN : 0;
		if (!f) break;
		if (fl & f) error_at(P, "%s is written twice in this function pointer type", d);
		fl |= f; adv();
	}
	if (!fl) return NONE;
	if (!at(T_FN)) {
		error_at(P, "#alloc and #unsafe in a pointer type must precede fn: *#unsafe fn(...)");
		return mkf(N_TY_PTR, t, parse_type_one(), 0, 0, 0);   /* *#unsafe i32 goes on as *i32, with no second error */
	}
	u32 fn = parse_fn_type(t, m);
	nodes.v[fn].flags |= fl;
	return fn;
}
static u32 parse_fn_type(u32 t, int m) {
	if (m) error_at(t, "a function pointer is never mut: write *fn(...)");
	adv();
	expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		/* own before a name is the old mode, taken here so the checker can say where it goes; before a type it is the type's own */
		int old_own = at(T_OWN) && K(P + 1) == T_IDENT && K(P + 2) == T_COLON;
		int fl = old_own ? (adv(), F_OWN) : accept(T_MUT) ? F_MUT : 0;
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

/* the type a prefix (?, *, own, [N]) applies to: ????int nests, so it counts toward MAX_NEST */
static u32 type_operand(void) {
	if (nest_enter()) { nest_depth--; return mkf(N_TY_NUM, P, 0, 0, 0, 0); }
	u32 r = parse_type_one();
	nest_depth--;
	return r;
}
static u32 parse_type_one(void) {
	u32 t = P;
	if (at(T_LPAREN)) {
		/* ?(T | E), *(T | E): the parentheses group what | would split */
		adv();
		u32 in = parse_type();
		expect(T_RPAREN, ")");
		return in;
	}
	if (accept(T_OWN)) {
		/* own File: the prefix of a type declared own struct, enum or error; it sits on the name */
		u32 in = type_operand();
		if (NK(in) == N_TY_NAME || NK(in) == N_TY_NUM) nodes.v[in].flags |= F_OWN;   /* own int: the checker names it plain */
		else error_at(t, "own goes before the type name: own File, ?own File, Array[own File]");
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
		u32 bit = 0;   /* *m T: as writable as the argument bound to m */
		if (!m && type_bit_mark_at(P)) { layout_role(P, LAYOUT_TYPE_PREFIX); bit = 1 + TOKSTR(adv()); }
		if (at(T_DIRECTIVE)) { u32 fn = parse_marked_fn_type(t, m || bit); if (fn != NONE) return fn; }
		if (at(T_FN)) return parse_fn_type(t, m || bit);
		u32 in = type_operand();
		return mkf(N_TY_PTR, t, in, bit, m, 0);
	}
	if (accept(T_QUESTION)) { u32 in = type_operand(); return mk(N_TY_OPT, t, in, 0); }
	if (at(T_LBRACK) && fixed_count_at(P + 1)) {
		layout_role(P, LAYOUT_FIXED_ARRAY);
		int save_fill = no_fill_args; no_fill_args = 0;   /* it is for the element type: #enum_count(Tree[int]) has type arguments */
		adv(); u32 cnt = parse_primary(); expect(T_RBRACK, "]");
		no_fill_args = save_fill;
		u32 el = type_operand();
		return mk(N_TY_FIXED, t, el, cnt);
	}
	if (at(T_LBRACK) && K(P + 1) == T_RBRACK) return parse_slice(t);
	if (at(T_STRUCT)) { adv(); u32 s, c; parse_fields(&s, &c, 0); return mk(N_TY_ANON, t, s, c); }
	if (at(T_DIRECTIVE) && !strcmp(str_of(TOKSTR(P)), "#uint_for_bits")) {
		adv(); expect(T_LPAREN, "(");
		int save_fill = no_fill_args; no_fill_args = 0;   /* #uint_for_bits(#enum_count(Tree[int])) has type arguments */
		u32 cnt = parse_expr();
		no_fill_args = save_fill;
		expect(T_RPAREN, ")");
		return mk(N_TY_UINT_BITS, t, cnt, 0);
	}
	if (at(T_DIRECTIVE) && !strcmp(str_of(TOKSTR(P)), "#text")) {
		saw_block_type = 1; adv(); return mk(N_TY_TEXT, t, 0, 0);
	}
	if (at(T_DIRECTIVE) && strcmp(str_of(TOKSTR(P)), "#block") == 0) {
		saw_block_type = 1;
		adv();
		int any = at(T_LPAREN) && K(P + 1) == T_DOTDOT && K(P + 2) == T_DOT;
		u32 s = 0, c = 0;
		if (any) {
			if (!decl_sig) error_at(P, "#block(...) is only valid in a #decl signature");
			adv(); adv(); adv(); expect(T_RPAREN, ")");
		} else s = parse_params(&c, 0, MAX_BLOCK_PARAMS, 0);
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		u32 rec = extra.n; xput(s); xput(c); xput(ret);
		return mkf(N_TY_BLOCK, t, rec, 0, 0, any);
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
	u32 open = expect(T_LPAREN, "(");
	u32 mark = list_begin();
	while (!at(T_RPAREN) && !at(T_EOF)) {
		u32 a;
		if (at(T_IDENT) && K(P + 1) == T_EQ) { u32 name = adv(); adv(); a = mk(N_NAMED, name, parse_expr(), 0); layout_role(name, LAYOUT_NAMED_ARG); layout_end(name); }
		else a = parse_expr();
		vpush(scratch, a);
		if (!accept(T_COMMA)) break;
	}
	expect(T_RPAREN, ")");
	layout_end(open);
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
/* an if parsed up to its else: N_IF, N_IFAS or N_IFLET, and what its node needs once the else is known */
typedef struct {
	int kind, fl;
	u32 t, a;                  /* the if token; the condition, the value matched, or for N_IFLET the name */
	u32 ty, val, guard, let;   /* N_IFAS: the type and the let of if let k = x as V; N_IFLET: the value */
	u32 then, then_tok, then_end, else_tok, ebind;
} IfHead;
static VEC(IfHead) if_heads;   /* the ifs of the else if chains being parsed, outermost first */
static ALWAYS_INLINE u32 parse_if_head(IfHead *h, int as_expr);

/* { a, b -> ... }, the arrow of Kotlin and Java: reported, and read as => */
static COLD void arrow_block(u32 r) {
	error_at(r, "a block's parameters end with =>: { a, b => ... }");
	toks.v[r].kind = T_FATARROW;
}

static u32 parse_value_cases(void);
VecU32 case_checks;
static int value_cases_seen;   /* parse_value_cases ran: the if whose condition it ends lowers it */
static u32 parse_block_expr(void) {
	if (K(P - 1) == T_EQEQ) {
		if (if_cond_start != NONE) { layout_role(P - 1, LAYOUT_VALUE_CASES); return parse_value_cases(); }
		/* Outside if, only parse as value cases when => appears at depth 1 so `x == { 1 }` stays a block expression
		   while `let y = x == { 1 => 2 }` still gets the `x == { cases } goes after if` diagnostic. */
		u32 q = P + 1; int depth = 1;
		while (K(q) != T_EOF && depth > 0) {
			int k = K(q);
			if (k == T_LBRACE || k == T_LPAREN || k == T_LBRACK) depth++;
			else if (k == T_RBRACE || k == T_RPAREN || k == T_RBRACK) depth--;
			else if (depth == 1 && k == T_FATARROW) { layout_role(P - 1, LAYOUT_VALUE_CASES); return parse_value_cases(); }
			q++;
		}
	}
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
		layout_role(t, LAYOUT_BLOCK_PARAMETERS);
		P = q;
		while (!at(T_FATARROW)) {
			accept(T_OWN);
			u32 m = accept(T_MUT) ? MUT_BIT : 0;
			u32 nt = said_name(expect(T_IDENT, "block parameter"), "block parameter", NAME_LOOP);
			if (np < MAX_BLOCK_PARAMS) ptoks[np++] = nt | m;
			else error_at(nt, "more than %u block parameters is not supported", MAX_BLOCK_PARAMS);
			if (!accept(T_COMMA)) break;
		}
		expect(T_FATARROW, "=>");
	}
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		vpush(scratch, parse_stmt());
		if (!nest_bailed && !at(T_RBRACE) && !at(T_NL) && !at(T_SEMI) && !redo_as_use()) { error_at(P, "expected newline after statement, found %s", tok_name(cur())); adv(); }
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
   call, Box[Ship].of(8)? Yes when every argument starts like a type, none is named, and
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

/* #embed("path"): the file's bytes, an entry in embeds that the code generator reads. The path is
   relative to the folder of the file that holds the directive. */
int parse_no_embed;   /* pomar fmt: the files are not read */
int parse_then_spans;   /* pomar fmt: every then-form if goes into then_spans */
VecThenSpan then_spans;
static void note_then(u32 if_tok, u32 then_tok, u32 then_end, u32 else_tok) {
	u32 else_end = P - 1;
	while (K(then_end) == T_NL) then_end--;
	while (else_tok != NONE && K(else_end) == T_NL) else_end--;
	ThenSpan s = {if_tok, then_tok, then_end, else_tok, else_tok == NONE ? NONE : else_end};
	vpush(then_spans, s);
}

/* ---- primary expressions: literals, names, directives, marks ---- */
static u32 parse_embed(u32 t) {
	expect(T_LPAREN, "(");
	if (!at(T_STR)) {
		error_at(P, "#embed takes a string literal path");
		while (!at(T_RPAREN) && !at(T_NL) && !at(T_EOF)) adv();
		if (at(T_RPAREN)) adv();
		return mk(N_BOOL, t, 0, 0);
	}
	const char *rel = str_of(TOKSTR(P));
	adv();
	expect(T_RPAREN, ")");
	if (parse_no_embed) return mk(N_EMBED, t, NONE, 0);
	char path[8192];
	const char *mp = mods.v[mod_id].path, *sl = strrchr(mp, '/');
	if (rel[0] == '/' || !sl) snprintf(path, sizeof path, "%s", rel);
	else snprintf(path, sizeof path, "%.*s/%s", (int)(sl - mp), mp, rel);
	u32 e = embed_add(path);
	if (e == NONE) { error_at(t, "#embed cannot read %s", path); return mk(N_BOOL, t, 0, 0); }
	return mk(N_EMBED, t, e, 0);
}

/* #build("key"): one fact about this build, a bool or Str literal. Only std/build.pmr's statics use it. */
int build_value(const char *key, const char **str);   /* load.c: 0 or 1, 2 for a Str in *str, -1 for no such key */
static u32 parse_build(u32 t) {
	expect(T_LPAREN, "(");
	if (!at(T_STR)) { error_at(P, "#build takes a string literal"); return mk(N_BOOL, t, 0, 0); }
	const char *key = str_of(TOKSTR(P));
	adv();
	expect(T_RPAREN, ")");
	if (parse_no_embed) return mk(N_BOOL, t, 0, 0);   /* pomar fmt: any file, nothing is built */
	if (!mods.v[mod_id].is_std) {
		error_at(t, "#build is for std/build.pmr: import \"std/build\" and use build::DEBUG, build::OS, ...");
		return mk(N_BOOL, t, 0, 0);
	}
	const char *s = NULL;
	int v = build_value(key, &s);
	if (v < 0) { error_at(t, "#build has no key %s", key); return mk(N_BOOL, t, 0, 0); }
	if (v == 2) return mk(N_STR, t, intern(s, (u32)strlen(s)), 0);
	return mkf(N_BOOL, t, 0, 0, 0, v);
}

/* mut x.f(...) marks x, the receiver of the call it covers: the call is (&mut x).f(...), or (mut p).f(...) for a
   pointer, which the checker tells apart. In a chain that is the last call, mut a.get().put(v) marks a.get();
   parentheses pick another, (mut a.get().fix()).show(). Without a call it is the mark of a pointer argument, f(mut p) */
static u32 mut_mark(u32 t, u32 e, u32 bit) {
	u32 x = e;
	while (NK(x) == N_FIELDX || NK(x) == N_INDEX) x = NA(x);
	if (NK(x) != N_DOTCALL) return mkf(N_MARK, t, e, bit, 0, MARK_MUT);
	u32 m = mkf(N_MARK, t, NA(x), bit, F_RECVMUT, MARK_MUT);   /* mkf may move nodes.v */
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
	/* the edit: the parentheses and what they hold become mut x, or #unsafe mut g */
	u32 open = a, end = b;
	while (open > 0 && m->src[open] != '(') open--;
	while (end > from && m->src[end - 1] == ' ') end--;
	if (m->src[open] == '(') {
		char *text = xfmt("%smut %.*s", uns ? "#unsafe " : "", (int)(end - from), m->src + from);
		diag_fix_stage(open, b + 1 - open, text);
		free(text);
	}
	error_code_at(NT(e), DCODE_PAREN_RECEIVER, NONE, "write %smut %.*s.%s(...)", uns ? "#unsafe " : "", (int)(b - from), m->src + from, fn);
	n_repaired++;
	return mkf(N_MARK, NT(e), in, 0, F_RECVMUT | (uns ? F_UNSAFEFN : 0), MARK_MUT);
}

/* no expression starts here: the error, with a hint for the habits that reach this point */
COLD static u32 primary_error(u32 t) {
	if (nest_bailed) return mk(N_BOOL, t, 0, 0);
	if (at(T_PIPE)) error_at(P, "there are no |a, b| lambdas: write { a, b => a < b }");
	else if (at(T_DOT) && K(P + 1) == T_INT) error_at(P, "a float needs a leading digit: write 0.5 instead of .5");
	else if ((at(T_INT_T) || at(T_I64_T)) && (K(P + 1) == T_DOT || K(P + 1) == T_COLONCOLON))
		error_at(P, "integer limits live in math: import \"std/math\" and write math::MAX_INT");
	else if (at(T_FN)) {
		error_at(P, "there are no nested functions: declare it at the top level, or pass a { x => ... } block");
		skip_stmt_rest();
		return mk(N_BOOL, t, 0, 0);
	} else if (at(T_ORELSE)) {
		error_at(P, "a line cannot start with orelse: end the line above with it, as in f(x) orelse");
		skip_stmt_rest();
		return mk(N_BOOL, t, 0, 0);
	} else if (at(T_LOOP) || at(T_WHILE) || at(T_FOR)) {
		error_at(P, "%s is a statement, not a value: declare let mut v first and set it in the loop", tok_name(cur()));
		skip_stmt_rest();
		return mk(N_BOOL, t, 0, 0);
	}
	else if (at(T_LET) && K(P - 1) == T_AND && if_cond_start != NONE) {
		/* if let a = x and let b = y: the rest of the condition is skipped, so the body still parses as the body */
		error_at(P, "let is no condition after and: an if binds one value, so nest them, if let a = x { if let b = y { ... } }");
		while (!at(T_LBRACE) && !at(T_NL) && !at(T_EOF)) adv();
		return mk(N_BOOL, t, 0, 0);
	}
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
					error_at(P, "interpolation has no format suffix: write ${Fixed.from(x, 2)} instead of ${x:.2}");
					while (!at(T_STR_MID) && !at(T_STR_TAIL) && !at(T_NL) && !at(T_EOF)) adv();
					if (at(T_STR_MID) || at(T_STR_TAIL)) continue;
				} else if (!nest_bailed) error_at(P, "expected } to close the ${ in the string");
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
	case T_NONE: adv(); return mk(N_NONE, t, 0, 0);
	case T_IDENT:
		adv();
		if (at(T_COLONCOLON)) {
			adv();
			if (at(T_TIDENT)) {
				u32 ty = parse_type_name(TOKSTR(t), 2);
				return mk(N_TYPEREF, NT(ty), ty, 0);
			}
			u32 nt = expect(T_IDENT, "name after ::");
			return mk(N_QUAL, nt, TOKSTR(t), TOKSTR(nt));
		}
		return mk(N_IDENT, t, TOKSTR(t), 0);
	case T_TIDENT: {
		u32 ty = parse_type_name(NONE, 2);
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
		if (fixed_type_in_expr(P)) {
			/* [N]T(fill = x) or [N]T[a, b, c] */
			int save = no_fill_args; no_fill_args = 1;
			u32 ty = parse_type_one();
			layout_end(t);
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
	case T_INT_T: case T_UINT_T: case T_USIZE_T: case T_ISIZE_T: case T_I8_T: case T_I16_T: case T_I32_T: case T_I64_T:
	case T_U8_T: case T_U16_T: case T_U32_T: case T_U64_T: case T_F32_T: case T_F64_T:
		if (K(P + 1) == T_LPAREN) {
			/* u8(x): a checked conversion; a numeric type keyword before ( can be nothing else */
			adv(); adv();
			u32 ty = mkf(N_TY_NUM, t, 0, 0, 0, K(t) - T_INT_T);
			u32 e = parse_expr();
			expect(T_RPAREN, ")");
			return mkf(N_CAST, t, ty, e, 0, CAST_CHECKED);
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
			return mkf(N_CAST, t, ty, e, 0, d[1] == 'b' ? CAST_BITS : CAST_PLAIN);
		}
		if (!strcmp(d, "#sizeof")) { expect(T_LPAREN, "("); u32 ty = parse_type(); expect(T_RPAREN, ")"); return mk(N_SIZEOF, t, ty, 0); }
		if (!strcmp(d, "#typeid")) { expect(T_LPAREN, "("); u32 ty = parse_type(); expect(T_RPAREN, ")"); return mkf(N_SIZEOF, t, ty, 0, 0, 1); }
		if (!strcmp(d, "#enum_count")) { expect(T_LPAREN, "("); u32 ty = parse_type(); expect(T_RPAREN, ")"); return mkf(N_SIZEOF, t, ty, 0, 0, 2); }
		if (!strcmp(d, "#tag")) {
			expect(T_LPAREN, "(");
			u32 e = parse_expr();
			expect(T_RPAREN, ")");
			return mkf(N_CAST, t, mkf(N_TY_NUM, t, 0, 0, 0, 0), e, 0, CAST_TAG);
		}
		if (!strcmp(d, "#embed")) return parse_embed(t);
		if (!strcmp(d, "#caller_location")) return mk(N_CALLER_LOCATION, t, 0, 0);
		if (!strcmp(d, "#build")) return parse_build(t);
		if (!strcmp(d, "#alloc")) return mk(N_ALLOC, t, parse_unary(), 0);
		/* #dump e and #debugger: calls to the builtins named "#dump" and "#debugger", names source cannot write.
		   A place, or own/mut/& of one, is flagged instead of wrapped, so every place and move rule sees it as written. */
		if (!strcmp(d, "#dump") || !strcmp(d, "#debugger")) {
			u32 mark = list_begin();
			if (d[2] == 'u') {
				u32 e = parse_expr(), p = e;
				while (NK(p) == N_MARK || NK(p) == N_ADDR || NK(p) == N_UNSAFE) p = NA(p);
				int k = NK(p);
				if (k == N_IDENT || k == N_QUAL || k == N_FIELDX || k == N_INDEX || k == N_DEREF) { nodes.v[p].flags |= F_DUMP; return e; }
				vpush(scratch, e);
			}
			u32 c; u32 s = list_end(mark, &c);
			return call_node(N_CALL, t, mk(N_IDENT, t, TOKSTR(t), 0), s, c, NULL, 0);
		}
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

/* ---- postfix and unary: calls and their type arguments, fields, indexing ---- */
/* At `[`: does the matching `]` come right before `(`? Then the brackets hold type
   arguments of a call, f[T](x); otherwise they index. Safe because nothing is called
   through an index (there are no function values). */
static int targs_ahead(u32 token) {
	u32 q = token; int depth = 0;
	for (; K(q) != T_EOF; q++) {
		int k = K(q);
		if (k == T_LPAREN || k == T_LBRACK) depth++;
		else if (k == T_RPAREN || k == T_RBRACK) { if (--depth == 0) return k == T_RBRACK && K(q + 1) == T_LPAREN; }
	}
	return 0;
}

/* `[T, U]` before call arguments; returns the count, types in out (at most 16) */
static u32 parse_targs(u32 *out) {
	layout_role(P, LAYOUT_TYPE_ARGUMENTS);
	adv(); /* [ */
	u32 n = 0;
	while (!at(T_RBRACK) && !at(T_EOF)) {
		u32 tk = P;
		u32 t = parse_type_arg();
		if (n < MAX_TYPE_ARGS) out[n++] = t; else { n++; over_limit(tk, n, MAX_TYPE_ARGS, "type arguments"); }
		if (!accept(T_COMMA)) break;
	}
	expect(T_RBRACK, "]");
	return n < MAX_TYPE_ARGS ? n : MAX_TYPE_ARGS;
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
			if (at(T_LBRACK) && targs_ahead(P)) nt = parse_targs(targs);
			if (at(T_LPAREN)) {
				u32 c; u32 s = parse_args(&c);
				if (NK(e) == N_TYPEREF && !nt && !strcmp(str_of(TOKSTR(name)), "with_fields")) {
					e = call_node(N_CALL, name, e, s, c, NULL, 0);
					nodes.v[e].aux = CALL_FIELDS;
				}
				else e = call_node(N_DOTCALL, name, e, s, c, targs, nt);
			}
			else e = mk(N_FIELDX, name, e, 0);
		} else if (at(T_LBRACK) && targs_ahead(P)) {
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

/* the operand of a prefix operator: - - x nests with no parentheses, so it counts toward MAX_NEST */
static u32 prefix_operand(void) {
	if (nest_enter()) { nest_depth--; return mk(N_BOOL, P, 0, 0); }
	u32 r = parse_unary();
	nest_depth--;
	return r;
}
static u32 parse_unary(void) {
	u32 t = P;
	switch (cur()) {
	case T_PLUS:
		if (P > 0 && K(P - 1) == T_PLUS) { error_at(t, "there is no ++: write set i += 1"); adv(); return mk(N_BOOL, t, 0, 0); }
		break;
	case T_MINUS: adv(); return mkf(N_UN, t, prefix_operand(), 0, 0, T_MINUS);
	case T_NOT: {
		adv();
		u32 e = mkf(N_UN, t, prefix_operand(), 0, 0, T_NOT);
		/* not a == b reads two ways; not a and b reads one way everywhere, so and/or are fine */
		int c = op_class[cur()];
		if ((c > 2 && c <= OP_ORELSE) || (c == OP_AS && !is_numeric_kw(K(P + 1)))) return not_chain(t, e);
		return e;
	}
	case T_TILDE: adv(); return mkf(N_UN, t, prefix_operand(), 0, 0, T_TILDE);
	case T_STAR:
		if (P > 0 && K(P - 1) == T_STAR) error_at(t - 1, "there is no **: write pow(a, b)");
		adv(); return mk(N_DEREF, t, prefix_operand(), 0);
	case T_AMP: {
		adv();
		int m = accept(T_MUT) ? F_MUT : 0;
		u32 bit = 0;   /* &m x: &mut x when m is mut, &x when it is not */
		if (!m && at(T_IDENT) && is_bit(TOKSTR(P)) && bit_mark_follows(P)) { layout_role(P, LAYOUT_MUTABILITY); bit = 1 + TOKSTR(adv()); }
		return mkf(N_ADDR, t, prefix_operand(), bit, m, 0);
	}
	case T_OWN: adv(); return mkf(N_MARK, t, prefix_operand(), 0, 0, MARK_OWN);
	case T_MUT: adv(); return mut_mark(t, prefix_operand(), 0);
	case T_IDENT:
		/* m p, m x.f(): mut p when m is mut, p when it is not */
		if (is_bit(TOKSTR(P)) && bit_mark_follows(P)) { layout_role(P, LAYOUT_MUTABILITY); adv(); return mut_mark(t, prefix_operand(), 1 + TOKSTR(t)); }
		break;
	}
	return parse_postfix();
}

/* ---- binary operators: orelse, tiers, what needs parentheses ---- */
/* The right side of orelse: return/break/continue, a block, `name block`, or an expression. */
static u32 parse_orelse_rhs(u32 *kind, u32 *bind) {
	*bind = NONE;
	if (at(T_IDENT) && K(P + 1) == T_LBRACE) { *bind = said_name(adv(), "error name", NAME_PLAIN); *kind = ORELSE_BLOCK; return parse_block(); }
	if (at(T_LBRACE)) { *kind = ORELSE_BLOCK; return parse_block(); }
	*kind = ORELSE_EXPR;
	if (at(T_RETURN) || at(T_BREAK) || at(T_CONTINUE)) return parse_stmt();
	return parse_unary();
}


/* x?: not a form. Reported, and taken as x orelse return, so the checker runs in the same pass. */
static COLD u32 repair_question(u32 lhs) {
	u32 q = adv();
	int k = cur();
	if (k == T_IDENT || k == T_TIDENT || k == T_INT || k == T_FLOAT || k == T_STR || k == T_LPAREN || k == T_MINUS || k == T_TRUE || k == T_FALSE || k == T_NONE) {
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
	error_at(q, "there is no ?: write orelse return");
	n_repaired++;
	u32 rec = extra.n; xput(ORELSE_EXPR); xput(NONE); xput(mk(N_RETURN, q, NONE, 0));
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
	return mkf(N_CAST, t, mkf(N_TY_NUM, ty, 0, 0, 0, K(ty) - T_INT_T), lhs, 0, CAST_CHECKED);
}

/* not a == b: reported with both readings; from is the not, op the first operator after its operand */
static COLD void not_needs_parens(u32 from, u32 op) {
	Module *m = &mods.v[toks.v[from].mod];
	u32 a = toks.v[from + 1].off, b = toks.v[op].off, c = toks.v[P - 1].off + tok_len(P - 1);
	while (b > a && (m->src[b - 1] == ' ' || m->src[b - 1] == '\t')) b--;
	error_at(from, "not needs parentheses: write not (%.*s) or (not %.*s) %.*s", (int)(c - a), m->src + a, (int)(b - a), m->src + a,
		(int)(c - toks.v[op].off), m->src + toks.v[op].off);
}

/* x as V beside another operator: from..to is the x as V, t its as */
static COLD void as_needs_parens(u32 t, u32 from, u32 to) {
	Module *m = &mods.v[toks.v[t].mod];
	u32 a = toks.v[from].off, b = toks.v[to].off + tok_len(to);
	error_at(t, "x as V mixes with no other operator: write (%.*s)", (int)(b - a), m->src + a);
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

/* Only source operators get spans. The comparisons synthesized for value cases share
   tokens with their patterns and have no corresponding infix expression to print. */
static u32 binary_node(u32 token, u32 lhs, u32 rhs, int kind) {
	Module *m = &mods.v[mod_id];
	if (UNLIKELY(m->layout != NULL)) {
		u32 i = token - m->tok_first;
		if (m->layout[i].role != LAYOUT_VALUE_CASES) m->layout[i].role = LAYOUT_INFIX;
		m->layout[i].value_end = P;
	}
	return mkf(N_BIN, token, lhs, rhs, 0, kind);
}

/* A chain that mixes tiers, a bit operator, orelse, a repair, or a not before an operator: the operators waiting
   for their right operand sit on a small stack, at most one per tier. Entered from parse_expr with lhs parsed and,
   when pt is a token, the operator pt (kind pk, tier pc) and its right operand rhs parsed too, the next token
   being an operator of another tier. not_at: an operand that is a not, to report when an operator follows it. */
static u32 parse_expr_mixed(u32 lhs, u32 start, u32 pt, int pk, int pc, u32 rhs, u32 rstart) {
	int lhs_tier = 0;      /* the tier of the operator that made lhs here, 0 for an operand */
	u32 lhs_wide = NONE;   /* lhs is a comparison with an arithmetic or range operand: its token, not a plain operand of and/or */
	u32 lhs_start = start; /* the first token of lhs */
	/* waiting: left operand, its first token, tier and wideness; token, operator, tier */
	u32 sv[8], st[8], sstart[8]; int sop[8], stier[8], sltier[8]; u32 swide[8]; int sp = 0;
	int chain = -1;        /* the untiered operator of this chain */
	int tiered = 0, mixed = 0;
	u32 as_from = NONE, as_to = NONE, as_tok = NONE;   /* the tokens of an x as V in this chain, which must stand alone */
	if (pt != NONE) {
		sv[0] = lhs; st[0] = pt; sstart[0] = start; sop[0] = pk; stier[0] = pc; sltier[0] = 0; swide[0] = NONE;
		sp = 1; lhs = rhs; lhs_start = rstart; tiered = 1;
	}
	u32 opnd = lhs_start;  /* the first token of the last operand, the x of an x as V */
#define PUSH(t, k, c) do { \
	sv[sp] = lhs; st[sp] = (t); sstart[sp] = lhs_start; sop[sp] = (k); stier[sp] = (c); sltier[sp] = lhs_tier; swide[sp] = lhs_wide; sp++; \
} while (0)
#define REDUCE_TO(c) while (sp && stier[sp - 1] >= (c)) { \
		sp--; \
		if (stier[sp] == 3) lhs_wide = arith_operand(lhs, lhs_tier) || arith_operand(sv[sp], sltier[sp]) ? st[sp] : NONE; \
		else if (stier[sp] <= 2) { \
			if (lhs_tier > 3 || lhs_wide != NONE) operand_needs_parens(st[sp], lhs_start, P - 1, lhs_wide); \
			if (sltier[sp] > 3 || swide[sp] != NONE) operand_needs_parens(st[sp], sstart[sp], st[sp] - 1, swide[sp]); \
			lhs_wide = NONE; \
		} else lhs_wide = NONE; \
		lhs = binary_node(st[sp], sv[sp], lhs, sop[sp]); lhs_tier = stier[sp]; lhs_start = sstart[sp]; \
	}
	for (;;) {
		int k = cur();
		int c = op_class[k];
		if (!c) break;
		if (c == OP_QUESTION) { REDUCE_TO(1); lhs = repair_question(lhs); lhs_tier = 0; continue; }
		if (c == OP_AS && is_numeric_kw(K(P + 1))) { REDUCE_TO(1); lhs = repair_as_num(lhs); lhs_tier = 0; continue; }
		if (c == OP_AS) {   /* x as V: a tag test that mixes with no other operator; an if takes it apart again to narrow */
			int alone = !sp && !lhs_tier && chain == -1 && as_from == NONE;
			u32 x_from = opnd;
			REDUCE_TO(1);
			u32 t = adv();
			u32 ty;
			if (at(T_IDENT) && K(P + 1) == T_COLONCOLON) { u32 q = TOKSTR(adv()); adv(); ty = parse_type_name(q, 0); }
			else ty = parse_type_name(NONE, 0);
			if (at(T_DOT) && K(P + 1) == T_LBRACE) {
				/* if x as T.{: parse_if reads the arms */
				if (lhs_start == if_cond_start && sp == 0 && lhs_tier == 0) { lhs = mkf(N_IS, t, ty, lhs, 0, 0); break; }
				Module *m = &mods.v[toks.v[t].mod];
				u32 o0 = toks.v[lhs_start].off, o1 = toks.v[P - 1].off + tok_len(P - 1);
				error_at(t, "a match on every variant goes in an if: write if %.*s.{ ... }", (int)(o1 - o0), m->src + o0);
				adv();
				lhs = parse_match_arms(lhs, ty, 0, t); lhs_tier = 0; lhs_wide = NONE;
				continue;
			}
			if (!alone && !mixed) { mixed = 1; as_needs_parens(t, x_from, P - 1); }
			as_from = x_from; as_to = P - 1; as_tok = t;
			lhs = mkf(N_IS, t, ty, lhs, 0, 0); lhs_tier = 0; lhs_wide = NONE;
			continue;
		}
		if (as_from != NONE && !mixed) { mixed = 1; as_needs_parens(as_tok, as_from, as_to); }
		if (c <= 6) {
			if (chain != -1 && !mixed) { mixed = 1; error_code_at(P, DCODE_MIXED_OPERATORS, NONE, "mixed operators need parentheses"); }
			REDUCE_TO(c);
			u32 t = adv();
			if (c == 3 && lhs_tier == 3) error_at(t, "comparison chains are not allowed, use parentheses");
			PUSH(t, k, c);
			opnd = lhs_start = P; lhs = parse_unary(); lhs_tier = 0; lhs_wide = NONE;
			tiered = 1;
			continue;
		}
		if ((tiered || (chain != -1 && chain != k)) && !mixed) { mixed = 1; error_code_at(P, DCODE_MIXED_OPERATORS, NONE, "mixed operators need parentheses"); }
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
		opnd = P;
		u32 rhs2 = parse_unary();
		lhs = binary_node(t, lhs, rhs2, k);
	}
	REDUCE_TO(1);
#undef REDUCE_TO
#undef PUSH
	return lhs;
}

/* an operand, or a chain of operators of one tier, flat and left to right: the common case. Anything else
   goes to parse_expr_mixed the moment it shows. */
static ALWAYS_INLINE u32 parse_expr_in(void) {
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
		if (c2 == c) { lhs = binary_node(t, lhs, rhs, k); n_ops++; k = k2; continue; }
		if (!c2) return binary_node(t, lhs, rhs, k);
		return parse_expr_mixed(lhs, start, t, k, c, rhs, rstart);
	}
}
static u32 parse_expr(void) {
	u32 first = P, expr = parse_expr_in();
	Module *m = &mods.v[mod_id];
	if (UNLIKELY(m->layout != NULL)) m->layout[first - m->tok_first].end = P;
	return expr;
}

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
		error_at(NT(e),
			"there is no %s: write if x == { 1 => ... 2, 3 => ... else => ... } for values, if x as Enum.{ A => ... B => ... } for an enum", w);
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
		if (!nest_bailed && !at(T_RBRACE) && !at(T_NL) && !at(T_SEMI) && !redo_as_use()) {
			u32 last = scratch.v[scratch.n - 1];
			if ((unsigned)(cur() - T_EQ) <= T_SLASHEQ - T_EQ && NK(last) == N_EXPRSTMT) { scratch.v[scratch.n - 1] = repair_set(last); skip_nl(); continue; }
			if (stmt_end_hint(last)) { }
			else if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && !strcmp(str_of(NA(NA(last))), "defer"))
				error_at(NT(last), "there is no defer: consume own values on every return; the compiler checks each path");
			else if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && !strcmp(str_of(NA(NA(last))), "const"))
				error_at(NT(last), "there is no const: write let MAX = 10");
			/* i++ swallowed the newline after it: reported already, the next line is a statement */
			else if (K(P - 1) == T_PLUS && P >= 2 && K(P - 2) == T_PLUS) { skip_nl(); continue; }
			else if ((K(P - 1) == T_INT || K(P - 1) == T_FLOAT) && toks.v[P].off == toks.v[P - 1].off + tok_len(P - 1)) {   /* 0xFFu8 */
				Module *m = &mods.v[toks.v[P].mod];
				error_at(P - 1, "a literal has no type suffix: write %.*s(%.*s), or give the let its type",
					(int)tok_len(P), m->src + toks.v[P].off, (int)tok_len(P - 1), m->src + toks.v[P - 1].off);
			}
			else error_at(P, "expected newline after statement, found %s", tok_name(cur()));
			skip_stmt_rest();
		}
		skip_nl();
	}
	expect(T_RBRACE, "}");
	layout_end(t);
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
COLD static u32 parse_use(void) {
	u32 t = adv();
	parsed_use = 1;
	u32 start = extra.n, n = 0;
	do { xput(expect(T_IDENT, "module name")); n++; } while (accept(T_COMMA));
	return mk(N_USE, t, start, n);
}

/* ---- if: its bodies, value cases, match arms ---- */
static u32 parse_then_body_in(void);
/* if a then if b then ...: no bracket, so it counts toward MAX_NEST here */
static u32 parse_then_body(void) {
	if (nest_enter()) { nest_depth--; return mk(N_BOOL, P, 0, 0); }
	u32 r = parse_then_body_in();
	nest_depth--;
	return r;
}
static u32 parse_then_body_in(void) {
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
	else {
		/* then is for an arm that leaves; any other statement gets the block */
		int leaves = NK(body) == N_RETURN || NK(body) == N_BREAK || NK(body) == N_CONTINUE;
		error_at(t, leaves ? "if needs then or a block: write %.*s then %.*s" : "if needs then or a block: write %.*s { %.*s }",
			(int)(b - a), m->src + a, (int)(c - toks.v[t].off), m->src + toks.v[t].off);
	}
	n_repaired++;
	return body;
}
static int body_ahead(void) { return !at(T_LBRACE) && !at(T_NL) && !at(T_RBRACE) && !at(T_EOF) && !at(T_SEMI); }

/* the body of an if: a block, or then and one statement */
static ALWAYS_INLINE u32 parse_if_body(u32 head, u32 *then_tok) {
	if (at(T_THEN)) { *then_tok = adv(); return parse_then_body(); }
	*then_tok = NONE;
	if (body_ahead()) return repair_body(head);
	return parse_block();
}
/* after else, when it is not else if: a block, or in the then form one statement */
static ALWAYS_INLINE u32 parse_else_body(u32 head, int then_form) {
	if (then_form) return parse_then_body();
	if (body_ahead()) return repair_body(head);
	return parse_block();
}

/* what an arm or a case does, after its =>: a block, or one statement, which is a block of one.
   A statement ends at a new line or a comma, since nothing else parts it from the next arm. */
static u32 parse_arm_body(const char *after) {
	if (!accept(T_FATARROW)) {
		error_at(P, "expected => after %s", after);
		u32 none = mk(N_BLOCK, P, 0, 0);
		skip_stmt_rest();
		return none;
	}
	if (at(T_LBRACE)) return parse_block();
	u32 t = P, mark = list_begin();
	vpush(scratch, parse_stmt());
	u32 c; u32 s = list_end(mark, &c);
	if (!at(T_NL) && !at(T_COMMA) && !at(T_SEMI) && !at(T_RBRACE) && !at(T_EOF)) {
		error_at(P, "expected a new line or , after the arm, found %s", tok_name(cur()));
		skip_stmt_rest();
	}
	return mk(N_BLOCK, t, s, c);
}

/* the cases of if x == { ... }: each a list of literals, constants or ranges, => and what it does, then else => */
static COLD u32 parse_value_cases(void) {
	u32 open = expect(T_LBRACE, "{");
	u32 mark = list_begin(), ncase = 0, els = NONE, over = 0;
	skip_nl();
	while (!at(T_RBRACE) && !at(T_EOF)) {
		if (at(T_ELSE)) {
			u32 et = adv();
			if (els != NONE) error_at(et, "a second else");
			els = parse_arm_body("else");
			skip_nl(); accept(T_COMMA); skip_nl();
			continue;
		}
		if (els != NONE) error_at(P, "the else case goes last");
		u32 first = P;
		u32 at_n = scratch.n, npat = 0;
		vpush(scratch, 0);
		do {
			skip_nl();
			u32 p = parse_unary();
			if (at(T_DOTDOT) || at(T_DOTDOTEQ)) { u32 rt = adv(); u32 hi = parse_unary(); p = binary_node(rt, p, hi, K(rt)); }
			vpush(scratch, p); npat++;
		} while (accept(T_COMMA));
		scratch.v[at_n] = npat;
		vpush(scratch, parse_arm_body("the case: 1, 2 => ..."));
		/* the cases become one chain of else ifs, as deep as there are cases */
		if (ncase < MAX_VALUE_CASES) ncase++; else if (!over++) error_at(first, "more than %u cases is not supported", MAX_VALUE_CASES);
		skip_nl(); accept(T_COMMA); skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 st = list_end(mark, &c);
	if (!ncase) error_at(open, "if x == { } needs a case: 1 => ...");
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
	if (NK(a) != N_INT && NK(a) != N_CHAR && NK(a) != N_STR && NK(a) != N_BOOL && NK(a) != N_NONE && NK(a) != N_IDENT) return 0;
	Module *m = &mods.v[toks.v[NT(a)].mod];
	u32 la = tok_len(NT(a)), lb = tok_len(NT(b));
	return la == lb && toks.v[NT(a)].mod == toks.v[NT(b)].mod && !memcmp(m->src + toks.v[NT(a)].off, m->src + toks.v[NT(b)].off, la);
}

/* the first x == c or x >= lo of the cases: its x is read to learn x's type */
static u32 first_case_test(const u32 *conds, u32 n) {
	u32 x = NONE;
	for (u32 i = 0; i < n && x == NONE; i++) x = conds[i];
	while (x != NONE && NK(x) == N_BIN && (NX(x) == T_OR || NX(x) == T_AND)) x = NA(x);
	return x;
}

/* if x == { A, B => ... C..=D => ... else => ... } becomes if x == A or x == B { } else if x >= C and x <= D { } else { }.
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
	u32 small[128], *conds = 2 * ncase <= 128 ? small : xrealloc(NULL, 2 * (size_t)ncase * sizeof *conds), *bodies = conds + ncase, n = 0;
	VecU32 seen = {0};
	for (u32 i = 0, at = rec; i < ncase; i++) {
		u32 np = extra.v[at++], cond = NONE;
		for (u32 k = 0; k < np; k++) {
			u32 p = extra.v[at++], c;
			int kind = NK(p);
			if (kind == N_BIN && (NX(p) == T_DOTDOT || NX(p) == T_DOTDOTEQ)) {
				u32 lo = mkf(N_BIN, NT(p), SREF(), NA(p), 0, T_GE);
				u32 hi = mkf(N_BIN, NT(p), SREF(), NB(p), 0, NX(p) == T_DOTDOT ? T_LT : T_LE);
				c = mkf(N_BIN, NT(p), lo, hi, 0, T_AND);
			} else {
				int ok = kind == N_INT || kind == N_FLOAT || kind == N_CHAR || kind == N_STR || kind == N_BOOL || kind == N_NONE || kind == N_QUAL || kind == N_TYPEREF ||
					kind == N_FIELDX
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
		u32 x = first_case_test(conds, n);
		if (x != NONE) { vpush(case_checks, call); vpush(case_checks, NA(x)); vpush(case_checks, rec); vpush(case_checks, ncase); }
	} else {
		/* with an else: the checker sees whether the cases list every value already, which leaves the else dead */
		u32 x = first_case_test(conds, n);
		if (x != NONE) { vpush(case_checks, els); vpush(case_checks, NA(x)); vpush(case_checks, rec); vpush(case_checks, ncase | CASE_HAS_ELSE); }
	}
	u32 chain = els;
	for (u32 i = n; i-- > 0;) {
		if (conds[i] == NONE) continue;
		u32 r = extra.n; xput(bodies[i]); xput(chain);
		chain = mk(N_IF, i ? NT(conds[i]) : t, conds[i], r);
	}
	if (conds != small) free(conds);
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
	int seen_else = 0;
	while (!at(T_RBRACE) && !at(T_EOF)) {
		u32 at_tok = P;
		int is_else = 0;
		if (accept(T_ELSE)) is_else = 1;
		else {
			if (seen_else) error_at(at_tok, "the else arm goes last");
			expect_type_name("variant name");
		}
		seen_else |= is_else;
		/* A, B => ...: A gets an empty body and runs B's */
		int shared = 0;
		while (!is_else && at(T_COMMA) && K(P + 1) == T_TIDENT) {
			adv();
			vpush(scratch, mkf(N_ARM, at_tok, mk(N_BLOCK, at_tok, 0, 0), 0, F_ARMSHARED | F_ARMJOIN, 0));
			at_tok = P; shared = F_ARMSHARED;
			expect_type_name("variant name");
		}
		u32 body = parse_arm_body(is_else ? "else" : "the variant: A => ...");
		vpush(scratch, mkf(N_ARM, at_tok, body, 0, shared, is_else));
		accept(T_COMMA);
		skip_nl();
	}
	expect(T_RBRACE, "}");
	u32 c; u32 s = list_end(mark, &c);
	u32 rec = extra.n;
	xput(ty); xput(c);
	for (u32 i = 0; i < c; i++) xput(extra.v[s + i]);
	xput(NONE);   /* AS_LET: parse_if sets it */
	return mkf(N_MATCH, t, scrut, rec, fl, 0);
}

/* whether the if condition starting at P has an as outside brackets, before its body */
static int cond_has_as(void) {
	int depth = 0;
	for (u32 r = P; K(r) != T_EOF; r++) {
		int k = K(r);
		if (k == T_LPAREN || k == T_LBRACK || (k == T_LBRACE && depth)) depth++;
		else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) { if (--depth < 0) return 0; }
		else if (depth) continue;
		else if (k == T_AS) return 1;
		else if (k == T_LBRACE || k == T_THEN) return 0;
	}
	return 0;
}

/* what parse_if needs of the head to go on with the then body; NONE says the if waits for its else */
static ALWAYS_INLINE u32 if_head(IfHead *h, int kind, int fl, u32 t, u32 a, u32 ty, u32 val, u32 guard, u32 let) {
	h->kind = kind; h->fl = fl; h->t = t; h->a = a; h->ty = ty; h->val = val; h->guard = guard; h->let = let;
	return NONE;
}

/* if let k = x as V and if let k = x as E.{ ... }: x is read once into k, a local of the if, and k is what narrows.
   is: the x as V after the =; the if carries the let (AS_LET), in scope in every arm and the else */
static u32 parse_if_let_as(IfHead *h, u32 t, u32 name, u32 is, u32 guard, u32 own_tok, int letmut, int value_own) {
	int fl = own_tok != NONE ? F_OWN : 0;
	if (letmut) error_at(name, "if let %s = x as V binds a read-only copy: for one to write, let mut %s = x, then if %s as V", str_of(TOKSTR(name)), str_of(TOKSTR(name)), str_of(TOKSTR(name)));
	if (value_own) error_at(name, "own goes on the binding: if let own %s = x as V", str_of(TOKSTR(name)));
	u32 ty = NA(is);
	u32 let = mkf(N_LET, name, NB(is), NONE, fl, 0);
	u32 scrut = mk(N_IDENT, name, TOKSTR(name), 0);
	if (at(T_DOT) && K(P + 1) == T_LBRACE) {
		adv();
		u32 match = parse_match_arms(scrut, ty, fl, t);
		AS_LET(match) = let;
		return match;
	}
	if (guard != NONE && fl == F_OWN) error_at(t, "if let own x as V takes no guard: nest the if inside the arm");
	return if_head(h, N_IFAS, fl, t, scrut, ty, NONE, guard, let);
}

/* the node of an if whose else is known: els is NONE, a block, a statement or the next if of an else if chain */
static u32 if_finish(const IfHead *h, u32 els) {
	int fl = h->fl | (h->then_tok != NONE ? F_THENFORM : 0);
	if (h->then_tok != NONE && parse_then_spans) note_then(h->t, h->then_tok, h->then_end, h->else_tok);
	u32 rec = extra.n;
	switch (h->kind) {
	case N_IF: xput(h->then); xput(els); return mkf(N_IF, h->t, h->a, rec, fl, 0);
	case N_IFAS: xput(h->ty); xput(h->then); xput(els); xput(h->guard); xput(h->let); return mkf(N_IFAS, h->t, h->a, rec, fl, 0);
	default:   /* N_IFLET */
		if (h->guard != NONE && h->ebind != NONE)
			error_at(h->ebind, "a guard after and has no error to bind: nest the if, if let x = v { if cond { ... } } else e { ... }");
		xput(h->val); xput(h->then); xput(els); xput(h->ebind); xput(h->guard);
		return mkf(N_IFLET, h->a, rec, 0, fl, 0);
	}
}

/* An else if chain is a loop here, not recursion, so its length costs no C stack: each if waits on if_heads
   for its else, and the nodes are made innermost first, in the order recursion made them. */
static u32 parse_if(int as_expr) {
	u32 base = if_heads.n, els = NONE;
	IfHead h = {0};   /* parse_if_head fills it whenever it gives NONE */
	for (;;) {
		u32 node = parse_if_head(&h, as_expr);
		if (node != NONE) {   /* a match or value cases: there is no else to wait for */
			if (if_heads.n == base) return node;
			els = node; h = if_heads.v[--if_heads.n];
			break;
		}
		h.then = parse_if_body(h.t, &h.then_tok);
		h.then_end = P - 1;
		h.else_tok = h.ebind = NONE;
		if (!peek_past_nl(T_ELSE)) break;
		h.else_tok = adv();
		if (h.kind == N_IFLET && at(T_IDENT) && K(P + 1) == T_LBRACE) h.ebind = said_name(adv(), "error name", NAME_PLAIN);
		if (!at(T_IF)) { els = parse_else_body(h.else_tok, h.then_tok != NONE); break; }
		vpush(if_heads, h);
		as_expr = 0;
	}
	for (;;) {
		u32 node = if_finish(&h, els);
		if (if_heads.n == base) return node;
		els = node; h = if_heads.v[--if_heads.n];
	}
}

/* an if up to its then body: fills h and gives NONE, or gives the whole node when nothing can follow it */
static ALWAYS_INLINE u32 parse_if_head(IfHead *h, int as_expr) {
	u32 t = expect(T_IF, "if");
	if (accept(T_LET)) {
		u32 own_tok = at(T_OWN) ? adv() : NONE;   /* if let own k = x as V */
		int letmut = accept(T_MUT);
		u32 name = said_name(expect(T_IDENT, "name"), "variable", NAME_PLAIN);
		expect(T_EQ, "=");
		int fl = 0;
		if (accept(T_OWN)) fl = F_OWN;
		u32 save_cond = if_cond_start; if_cond_start = P;   /* as T.{ may end the value */
		u32 val = parse_expr();
		if_cond_start = save_cond;
		u32 guard = NONE;
		/* if let v = o and v > 1: the value is the leftmost operand of the and chain, the rest a guard that sees v */
		if (NK(val) == N_BIN && NX(val) == T_AND) {
			u32 parent = NONE, x = val;
			while (NK(NA(x)) == N_BIN && NX(NA(x)) == T_AND) { parent = x; x = NA(x); }
			u32 left = NA(x);
			if (parent == NONE) guard = NB(x); else { nodes.v[parent].a = NB(x); guard = val; }
			val = left;
		}
		if (NK(val) == N_IS) return parse_if_let_as(h, t, name, val, guard, own_tok, letmut, fl);
		if (own_tok != NONE) error_at(own_tok, "if let own is for a match on an own value: if let own %s = x as V; an optional is taken with if let %s = own x", str_of(TOKSTR(name)), str_of(TOKSTR(name)));
		return if_head(h, N_IFLET, fl | (letmut ? F_MUT : 0), t, name, NONE, val, guard, NONE);
	}
	int fl = 0;
	if (at(T_OWN) && K(P + 1) != T_LPAREN) { adv(); fl = F_OWN; }            /* if own x as */
	else if (at(T_MUT) && K(P + 1) == T_IDENT && cond_has_as()) { adv(); fl = F_MUT; }   /* if mut p as; else mut marks a call, if mut x.f() */
	u32 save_cond = if_cond_start; if_cond_start = P;
	u32 cond = parse_expr();
	if_cond_start = save_cond;
	if (UNLIKELY(value_cases_seen)) {
		value_cases_seen = 0;
		if (NK(cond) == N_BIN && NK(NB(cond)) == N_VSWITCH) return lower_value_cases(t, NA(cond), NB(cond), as_expr);
	}
	if (at(T_IN)) { error_at(P, "there is no membership in: write xs.contains(value)"); adv(); parse_expr(); }
	/* if x as V narrows x: the test is the condition, or the leftmost operand of its and chain, the rest a guard */
	u32 is = NONE, guard = NONE;
	if (NK(cond) == N_IS) is = cond;
	else if (NK(cond) == N_BIN && NX(cond) == T_AND) {
		u32 parent = NONE, x = cond;
		while (NK(NA(x)) == N_BIN && NX(NA(x)) == T_AND) { parent = x; x = NA(x); }
		if (NK(NA(x)) == N_IS) {
			is = NA(x);
			if (parent == NONE) guard = NB(x); else { nodes.v[parent].a = NB(x); guard = cond; }
		}
	}
	if (is != NONE) {
		u32 ty = NA(is);
		cond = NB(is);
		if (at(T_DOT) && K(P + 1) == T_LBRACE) { adv(); return parse_match_arms(cond, ty, fl, t); }
		if (guard != NONE && fl == F_OWN) error_at(t, "if own x as V takes no guard: nest the if inside the arm");
		return if_head(h, N_IFAS, fl, t, cond, ty, NONE, guard, NONE);
	}
	if (fl) error_at(t, "%s here needs `as`", fl == F_OWN ? "own" : "mut");
	return if_head(h, N_IF, 0, t, cond, NONE, NONE, NONE, NONE);
}

/* ---- loops, and parse_stmt ---- */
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
		do {
			accept(T_OWN);
			u32 m = accept(T_MUT) ? MUT_BIT : 0;
			u32 v = said_name(expect(T_IDENT, "loop variable"), "loop variable", NAME_LOOP);
			if (nv < MAX_FOR_VARS) vars[nv++] = v | m;
			else error_at(v, "more than %u loop variables is not supported", MAX_FOR_VARS);
		} while (accept(T_COMMA));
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
COLD static int redo_as_use(void) {
	u32 last = scratch.v[scratch.n - 1];
	if (!at(T_IDENT) || !is_use_tok(P - 1)) return 0;
	if (NK(last) == N_EXPRSTMT && NK(NA(last)) == N_IDENT && NT(last) == P - 1) {
		P = NT(last);
		scratch.v[scratch.n - 1] = parse_use();
		layout_form(NT(last), scratch.v[scratch.n - 1]);
		return 1;
	}
	error_at(P - 1, "use goes in a block, it lasts to the end of the block");
	return 0;
}

static u32 parse_statement(void) {
	if (checking_names) function_statements++;
	u32 t = P;
	switch (cur()) {
	case T_LET: {
		adv();
		int fl = accept(T_MUT) ? F_MUT : accept(T_OWN) ? F_OWN : 0;
		if (at(T_MUT) || at(T_OWN)) { error_at(P, "let takes mut or own, not both: an own binding is already writable"); adv(); }
		u32 name = said_name(expect_value_name(), "variable", NAME_PLAIN);
		if (!fl && K(name) == T_IDENT && !strcmp(str_of(TOKSTR(name)), "_")) fl = F_DISCARD;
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
	case T_BREAK: adv(); return mk(N_BREAK, t, 0, parse_label_target());
	case T_CONTINUE: adv(); return mk(N_CONTINUE, t, 0, parse_label_target());
	case T_RETURN: {
		adv();
		u32 v = NONE;
		if (!at(T_NL) && !at(T_RBRACE) && !at(T_SEMI) && !at(T_ELSE) && !at(T_COMMA) && !at(T_RPAREN) && !at(T_RBRACK)) v = parse_expr();   /* ) and ]: (x orelse return).name */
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

static u32 parse_stmt(void) {
	u32 first = P, stmt = parse_statement();
	layout_form(first, stmt);
	return stmt;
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

/* the mutability parameters of the declaration being parsed: *m T, &m x and m x name one of them */
static StrId cur_bits[MAX_TYPE_ARGS]; static u32 n_cur_bits;
static int is_bit(StrId s) { for (u32 i = 0; i < n_cur_bits; i++) if (cur_bits[i] == s) return 1; return 0; }
void parse_set_bits(u32 rec) {
	n_cur_bits = 0;
	if (rec == NONE) return;
	for (u32 i = 0; i < extra.v[rec] && i < MAX_TYPE_ARGS; i++)
		if (extra.v[rec + 1 + i] & TPARAM_MUT) cur_bits[n_cur_bits++] = extra.v[rec + 1 + i] & TPARAM_NAME;
}

/* [T, U] after a declaration's name; NONE when there is none. A lowercase name, [T, m], is a mutability parameter */
static u32 parse_tparams(void) {
	n_cur_bits = 0;
	if (!at(T_LBRACK)) return NONE;
	adv();
	u32 names[16]; u32 n = 0;
	while (!at(T_RBRACK) && !at(T_EOF)) {
		u32 first = P, constraint = 0;
		if (K(P + 1) == T_TIDENT) {
			if (accept(T_OWN)) constraint = TPARAM_OWN;
			else if (at(T_IDENT) && !strcmp(str_of(TOKSTR(P)), "plain")) { layout_role(P, LAYOUT_TYPE_PREFIX); adv(); constraint = TPARAM_PLAIN; }
		}
		if (at(T_MUT) || at(T_OWN)) {
			error_at(P, "%s is not a parameter: a mutability parameter is a name, [T, m], and takes mut or ro where the type arguments go",
				tok_name(cur()));
			adv();
			if (!accept(T_COMMA)) break;
			continue;
		}
		int bit = at(T_IDENT);
		u32 t = bit ? adv() : expect(T_TIDENT, "a type parameter, like T, or a mutability parameter, like m");
		layout_end(first);
		for (u32 k = 0; k < n; k++) if ((names[k] & TPARAM_NAME) == TOKSTR(t)) error_at(t, "type parameter %s given twice", str_of(TOKSTR(t)));
		if (n < MAX_TYPE_ARGS) { names[n++] = TOKSTR(t) | (bit ? TPARAM_MUT : constraint); if (bit) cur_bits[n_cur_bits++] = TOKSTR(t); }
		else { n++; over_limit(t, n, MAX_TYPE_ARGS, "type parameters"); }
		if (!accept(T_COMMA)) break;
	}
	expect(T_RBRACK, "]");
	if (!n) error_at(P, "[] needs at least one type parameter");
	u32 kept = n < MAX_TYPE_ARGS ? n : MAX_TYPE_ARGS;
	u32 rec = extra.n; xput(kept); for (u32 k = 0; k < kept; k++) xput(names[k]);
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

/* #js_source("web/page.mjs"): a JS library for the wasm host, relative to this file. A missing file is an error on
   every target, so a typo shows on the first pomar check */
static u32 parse_js_source(void) {
	u32 t = adv(); expect(T_LPAREN, "(");
	u32 s = expect(T_STR, "a JS file path");
	if (at(T_COMMA)) error_at(P, "#js_source takes one file path and no options");
	while (!at(T_RPAREN) && !at(T_NL) && !at(T_EOF)) adv();
	expect(T_RPAREN, ")");
	if (K(s) == T_STR && !parse_no_embed) {
		const char *rel = str_of(TOKSTR(s));
		const char *mp = mods.v[mod_id].path, *sl = strrchr(mp, '/');
		char path[8192];
		if (rel[0] == '/' || !sl) snprintf(path, sizeof path, "%s", rel);
		else snprintf(path, sizeof path, "%.*s/%s", (int)(sl - mp), mp, rel);
		if (!is_file(path)) error_at(t, "#js_source: no file %s", path);
	}
	u32 rec = extra.n; xput(0);
	return mkf(N_LIBRARY, t, K(s) == T_STR ? TOKSTR(s) : 0, rec, 0, LIB_JS_SOURCE);
}

static u32 parse_decl(void) {
	u32 decl_first = P;
	int fl = 0;
	u32 link = NONE, impl = NONE, export_name = NONE;
	int exportfn = 0;
	int hook = FN_ORDINARY;
	int packed = 0, unsafefn = 0, allocfn = 0, builtinfn = 0;
	for (;;) {
		if (at(T_DIRECTIVE)) {
			const char *d = str_of(TOKSTR(P));
			if (!strcmp(d, "#unsafe")) { adv(); unsafefn = 1; continue; }
			if (!strcmp(d, "#alloc")) { adv(); allocfn = 1; continue; }
			if (!strcmp(d, "#builtin")) { adv(); builtinfn = 1; continue; }
			if (!strcmp(d, "#decl") || !strcmp(d, "#impl")) {
				if (hook) error_at(P, "a function takes one #decl or #impl directive");
				hook = !strcmp(d, "#impl") ? FN_IMPL : FN_DECL;
				adv();
				if (hook == FN_IMPL) {
					expect(T_LPAREN, "(");
					impl = expect(T_IDENT, "module name");
					if (accept(T_COLONCOLON)) expect(T_IDENT, "declared hook name");
					else error_at(impl, "qualify the hook with module::name, for example #impl(op::%s)", str_of(TOKSTR(impl)));
					expect(T_RPAREN, ")");
				}
				if (!at(T_FN)) error_at(P, "write pub before #decl or #impl, followed by fn");
				continue;
			}
			if (!strcmp(d, "#packed")) { adv(); packed = 1; continue; }
			if (!strcmp(d, "#export")) {
				if (exportfn) error_at(P, "a function takes one #export directive");
				exportfn = 1;
				adv();
				if (accept(T_LPAREN)) {
					u32 s = expect(T_STR, "string");
					if (K(s) == T_STR) export_name = TOKSTR(s);
					expect(T_RPAREN, ")");
				}
				continue;
			}
			if (exportfn && (!strcmp(d, "#js_source") || !strcmp(d, "#library") ||
			                !strcmp(d, "#framework") || !strcmp(d, "#c_source")))
				error_at(P, "#export marks a fn declaration");
			if (!strcmp(d, "#link")) { adv(); expect(T_LPAREN, "("); link = TOKSTR(expect(T_STR, "string")); expect(T_RPAREN, ")"); continue; }
			if (!strcmp(d, "#js_source")) return parse_js_source();
			if (!strcmp(d, "#library") || !strcmp(d, "#framework") || !strcmp(d, "#c_source")) {
				/* #library("SDL2", windows = "SDL2.lib", only = macos): a name, then per-platform overrides */
				int lib = d[1] == 'f' ? LIB_FRAMEWORK : d[1] == 'c' ? LIB_C_SOURCE : LIB_LIBRARY;
				u32 t = adv(); expect(T_LPAREN, "(");
				u32 s = expect(T_STR, lib == LIB_C_SOURCE ? "a C file path" : "library name");
				u32 kv[32]; u32 nkv = 0;
				while (accept(T_COMMA)) {
					u32 key = expect(T_IDENT, lib == LIB_C_SOURCE ? "include, define or only" : "linux, android, macos, windows or only");
					expect(T_EQ, "=");
					u32 val = at(T_STR) || at(T_IDENT) ? adv() : expect(T_STR, "a library name");
					const char *k = str_of(TOKSTR(key));
					if (lib == LIB_C_SOURCE && strcmp(k, "include") && strcmp(k, "define") && strcmp(k, "only"))
						error_at(key, "unknown key %s: use include, define or only", k);
					else if (lib != LIB_C_SOURCE && strcmp(k, "linux") && strcmp(k, "android") && strcmp(k, "macos") && strcmp(k, "windows") && strcmp(k, "only"))
						error_at(key, "unknown key %s: use linux, android, macos, windows or only", k);
					if (!strcmp(k, "only") && K(val) != T_IDENT) error_at(val, "only takes a platform name: only = macos");
					if (strcmp(k, "only") && K(val) != T_STR) error_at(val, "%s takes a library name in quotes", k);
					if (nkv < 30) { kv[nkv++] = TOKSTR(key); kv[nkv++] = TOKSTR(val); }
					else error_at(key, "more than 15 keys is not supported");
				}
				expect(T_RPAREN, ")");
				u32 rec = extra.n; xput(nkv / 2); for (u32 i = 0; i < nkv; i++) xput(kv[i]);
				return mkf(N_LIBRARY, t, TOKSTR(s), rec, 0, lib);
			}
		}
		if (accept(T_PUB)) { fl |= F_PUB; continue; }
		break;
	}
	u32 head = P + at(T_OWN);
	if (K(head) == T_IDENT && K(head + 1) == T_TIDENT && !strcmp(str_of(TOKSTR(head)), "error")) K(head) = T_ERROR;
	if (at(T_OWN) && (K(P + 1) == T_STRUCT || K(P + 1) == T_ENUM || K(P + 1) == T_ERROR)) { adv(); fl |= F_OWN; }
	u32 t = P;
	if (allocfn && !at(T_FN) && !at(T_EXTERN)) error_at(P, "#alloc marks a fn or extern fn declaration");
	if (unsafefn && !at(T_FN) && !at(T_LET)) error_at(P, "#unsafe before a declaration marks a fn or a global let mut: #unsafe fn name(...)");
	if (exportfn && !at(T_FN)) { error_at(P, "#export marks a fn declaration"); n_repaired++; }
	if (builtinfn && !at(T_FN) && !at(T_STRUCT)) error_at(P, "#builtin before a declaration marks a fn or a struct: #builtin fn name(...)");
	switch (cur()) {
	case T_FN: {
		adv();
		if (at(T_LPAREN)) {
			error_at(P, "there are no method declarations: write fn sum(p: Point) and call p.sum()");
			skip_stmt_rest(); return NONE;
		}
		/* fn Point.zero(): a function declared on a type of this module, called as Point.zero() */
		u32 owner = 0;
		if (at(T_IDENT) && K(P + 1) == T_DOT) {
			error_at(P, "a function is declared on a type in that type's module: fn Type.name(...), with no module in front");
			skip_stmt_rest(); return NONE;
		}
		if (at(T_TIDENT) && K(P + 1) == T_DOT) { owner = P; adv(); adv(); }
		/* fn Point(x: int, y: int) -> Point: the type's constructor, called as Point(1, 2); its name is the type's */
		u32 name;
		if (!owner && at(T_TIDENT) && (K(P + 1) == T_LPAREN || K(P + 1) == T_LBRACK)) { owner = P; name = adv(); }
		else name = said_name(expect(T_IDENT, "function name"), "function", NAME_FN);
		u32 tp = parse_tparams();
		/* An invalid export is discarded below; its ordinary declaration can still be checked. */
		int before_export = n_errors;
		if (exportfn && (hook || builtinfn)) error_at(name, "#export cannot be combined with #decl, #impl or #builtin");
		if (exportfn && owner) error_at(name, "#export marks a top-level fn, not a type function");
		if (exportfn && tp != NONE) error_at(name, "#export function %s cannot be generic", str_of(TOKSTR(name)));
		n_repaired += n_errors - before_export;
		if (hook && (builtinfn || unsafefn || allocfn || packed || link != NONE)) error_at(name, "a declared hook must be an ordinary fn");
		if (hook == FN_DECL && (tp == NONE || owner)) error_at(name, "#decl needs a generic fn with a dispatch type parameter");
		decl_sig = hook == FN_DECL;
		builtin_sig = builtinfn;
		saw_block_type = 0;
		checking_names = 1; function_statements = 0; short_locals.n = 0;
		u32 np; u32 ps = parse_params(&np, 1, MAX_PARAMS, fl & F_PUB);
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		builtin_sig = decl_sig = 0;
		u32 body = NONE, lazy = NONE;
		if (hook == FN_DECL) {
			if (at(T_LBRACE)) {
				error_at(P, "#decl fn cannot have a body");
				skip_body(0);
			}
		} else if (!builtinfn) {
			if (parse_lazy_std && mods.v[mod_id].is_std && at(T_LBRACE)) lazy = skip_body(1);
			if (lazy == NONE) body = parse_block();
		}
		finish_names();
		int is_exp = exportfn && !hook && !builtinfn && !owner && tp == NONE;
		u32 rec = extra.n; xput(ps); xput(np); xput(ret); xput(body); xput(lazy);
		if (hook == FN_IMPL) xput(impl);
		else if (is_exp) xput(export_name);
		u32 fnode = mkf(N_FN, name, rec, owner,
		                fl | (unsafefn ? F_UNSAFEFN : 0) | (allocfn ? F_ALLOCFN : 0) | (is_exp ? F_EXPORTFN : 0),
		                builtinfn ? FN_BUILTIN : hook);
		if (tp != NONE) push_generic(fnode, tp, decl_first);
		return fnode;
	}
	case T_STRUCT: {
		adv();
		u32 name = expect_type_name("struct name");
		u32 tp = parse_tparams();
		u32 s = 0, c = 0;
		if (builtinfn) {
			if (at(T_LBRACE)) {
				error_at(P, "a #builtin struct has no fields: the compiler supplies the layout");
				u32 fs, fc;
				parse_fields(&fs, &fc, 1);
			}
		}
		else parse_fields(&s, &c, 1);
		u32 node = mkf(N_STRUCT, name, s, c, fl | (packed ? F_PACKED : 0), builtinfn);
		if (tp != NONE) push_generic(node, tp, decl_first);
		return node;
	}
	case T_ENUM: {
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
			/* a comma after every variant but the last, on one line or many, as in Rust */
			if (!accept(T_COMMA)) {
				u32 q = P;
				while (K(q) == T_NL) q++;
				if (K(q) != T_RBRACE && K(q) != T_EOF) error_at(P, "variants are separated by commas: write , after %s", str_of(TOKSTR(vn)));
			}
			skip_nl();
		}
		expect(T_RBRACE, "}");
		u32 c; u32 s = list_end(mark, &c);
		u32 node = mkf(N_ENUM, name, s, c, fl, 0);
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
		u32 name = said_name(expect_value_name(), "global", NAME_GLOBAL);
		if (!m && K(name) == T_IDENT && !strcmp(str_of(TOKSTR(name)), "_")) fl |= F_DISCARD;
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
		c_names = 1;
		u32 np; u32 ps = parse_params(&np, 0, MAX_PARAMS, 0);
		c_names = 0;
		u32 ret = NONE;
		if (accept(T_ARROW)) ret = parse_type();
		u32 rec = extra.n; xput(ps); xput(np); xput(ret); xput(link);
		return mkf(N_EXTERN, name, rec, 0, fl | (allocfn ? F_ALLOCFN : 0), 0);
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
	/* past a nesting cut the tokens are what the cut left: its one error says it all */
	if (nest_bailed) { skip_stmt_rest(); return NONE; }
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
	repeated_decl++;
	u32 n = parse_decl();
	repeated_decl--;
	P = save_p; mod_id = save_mod;
	return n;
}

/* Skip the body at P and return its opening brace. Lazy std bodies containing a use must be
   parsed immediately: rewind and return NONE when stop_at_use is set. */
static int is_use_tok(u32 t);
static u32 skip_body(int stop_at_use) {
	u32 start = P, depth = 0;
	do {
		int k = cur();
		if (k == T_LBRACE) depth++;
		else if (k == T_RBRACE) depth--;
		else if (stop_at_use && k == T_IDENT && is_use_tok(P) && K(P + 1) == T_IDENT) { P = start; return NONE; }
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
	checking_names = 1; function_statements = 0; short_locals.n = 0;
	int save_depth = nest_depth, save_bailed = nest_bailed;
	nest_depth = 0; nest_bailed = 0;
	u32 b = parse_block();
	nest_depth = save_depth; nest_bailed = save_bailed;
	finish_names();
	P = save_p; mod_id = save_mod;
	return b;
}

/* a top-level let whose value is an integer literal: 1 and the value in *v */
static int static_int(u32 d, i64 *v) {
	if (NK(d) != N_STATIC || (NF(d) & (F_MUT | F_DISCARD))) return 0;
	u32 e = NA(d);
	int neg = NK(e) == N_UN && NX(e) == T_MINUS;
	if (neg) e = NA(e);
	if (NK(e) != N_INT) return 0;
	*v = neg ? (i64)(0ull - nums.v[NA(e)]) : (i64)nums.v[NA(e)];
	return 1;
}
/* the value of a top-level let static_int took, written in hex: 0x04 */
static int static_hex(u32 d) {
	u32 e = NA(d);
	if (NK(e) == N_UN) e = NA(e);
	const char *text = mods.v[toks.v[NT(e)].mod].src + toks.v[NT(e)].off;
	return text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
}
/* IDLE = 0, RUNNING = 1, DONE = 2: three or more constants in a row that count up by one are a closed set */
static COLD void say_counted(u32 *ds, u32 n) {
	size_t cap = 1, a = 0, b = 0;   /* either list: the names, a ", " before each */
	for (u32 i = 0; i < n && i < 4; i++) cap += strlen(str_of(TOKSTR(NT(ds[i])))) + 2;
	char *names = xrealloc(NULL, 2 * cap), *variants = names + cap;
	for (u32 i = 0; i < n && i < 4; i++) {
		const char *s = str_of(TOKSTR(NT(ds[i])));
		size_t len = strlen(s);
		if (i) { memcpy(names + a, ", ", 2); a += 2; memcpy(variants + b, ", ", 2); b += 2; }
		memcpy(names + a, s, len); a += len;
		for (int up = 1; *s; s++) {   /* NOT_APPLICABLE: NotApplicable */
			if (*s == '_') { up = 1; continue; }
			variants[b++] = up ? *s : (char)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s);
			up = 0;
		}
	}
	names[a] = 0; variants[b] = 0;
	const char *more = n > 4 ? ", ..." : "";
	warn_at(NT(ds[0]), "%s%s count up by one: a closed set is an enum, enum Name { %s%s }, and int(x) gives the number back",
		names, more, variants, more);
	free(names);
}
/* two constants of one family: their names agree up to and with the first _, T_INT and T_TIME */
static int same_prefix(u32 a, u32 b) {
	const char *x = str_of(TOKSTR(NT(a))), *y = str_of(TOKSTR(NT(b))), *cut = strchr(x, '_');
	return cut && cut > x && !strncmp(x, y, (size_t)(cut - x + 1));
}
static void lint_counted(u32 *ds, u32 n) {
	if (mods.v[mod_id].c_binding || mods.v[mod_id].quiet_lints) return;
	for (u32 i = 0; i < n;) {
		i64 v, w;
		u32 j = i + 1;
		/* from -1, 0 or 1: a run that starts higher is codes of a format, where an enum's tags from 0 do not fit */
		if (static_int(ds[i], &v) && v >= -1 && v <= 1) while (j < n && static_int(ds[j], &w) && w == v + (i64)(j - i)) j++;
		/* 0, 1, 2 or 1, 2, 3 (both bits) followed by 4, or 0x01, 0x02: bit flags, which an enum cannot hold */
		if (j - i >= 3) {   /* a run of 3 or more: v is set and every let in it is an int */
			i64 last = v + (i64)(j - i - 1), next_bit = 4;
			while (next_bit <= last) next_bit *= 2;
			int bits = j < n && static_int(ds[j], &w) && w == next_bit;
			for (u32 k = i; k < j && !bits; k++) bits = static_hex(ds[k]);
			/* T_INT = 3, T_UINT = 4, then T_TIME = 34: the family goes on past a gap, codes of a format */
			int gap = j < n && static_int(ds[j], &w) && w > last + 1 && same_prefix(ds[i], ds[j]);
			if (!bits && !gap) say_counted(ds + i, j - i);
		}
		i = j;
	}
}

/* what a declaration or an expression sets while it is parsed: a parse that stopped at too many errors left it set */
static void parse_flags_reset(void) {
	no_fill_args = 0; builtin_sig = 0; saw_block_type = 0; c_names = 0; value_cases_seen = 0; n_cur_bits = 0; if_cond_start = NONE;
	repeated_decl = 0; checking_names = 0; function_statements = 0; short_locals.n = 0;
	nest_depth = 0; nest_bailed = 0; if_heads.n = 0;
}
u32 parse_module(u32 mi) {
	parse_flags_reset();
	nest_bailed = mods.v[mi].too_deep;
	mod_id = mi;
	P = mods.v[mi].tok_first;
	for (u32 q = P; q < mods.v[mi].tok_end; q++) if (K(q) == T_EXTERN) { mods.v[mi].c_binding = 1; break; }
	if (mods.v[mi].is_std && mods.v[mi].c_binding) mods.v[mi].quiet_lints = 1;
	u32 mark = list_begin();
	skip_nl();
	while (!at(T_EOF)) {
		u32 first = P, d = parse_decl();
		layout_form(first, d);
		if (d != NONE) vpush(scratch, d);
		if (!at(T_NL) && !at(T_EOF) && !at(T_SEMI)) {
			if (!nest_bailed) error_at(P, "expected newline after declaration, found %s", tok_name(cur()));
			while (!at(T_NL) && !at(T_EOF)) adv();
		}
		skip_nl();
	}
	u32 c; u32 s = list_end(mark, &c);
	lint_counted(&extra.v[s], c);
	return mods.v[mi].root = mk(N_LIST, mods.v[mi].tok_first, s, c);
}

#include "parse_cache.h"

void parse_reset(void) {
	nodes.n = 0; extra.n = 0; scratch.n = 0; generics.n = 0; case_checks.n = 0;
	P = 0; mod_id = 0; parse_no_embed = 0; parsed_use = 0;
	parse_flags_reset();
}
/* the library formats a buffer between queries: what it parses is taken back off */
void parse_marks(u32 *nn, u32 *ne, u32 *ng) { *nn = nodes.n; *ne = extra.n; *ng = generics.n; }
void parse_truncate(u32 nn, u32 ne, u32 ng) {
	nodes.n = nn; extra.n = ne; generics.n = ng; parse_no_embed = 0;
	parse_flags_reset();
	while (case_checks.n >= 4 && case_checks.v[case_checks.n - 4] >= nn) case_checks.n -= 4;
}
