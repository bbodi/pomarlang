/* The lexer. One pass over a module's bytes, appending to the global token array.
 * Newlines become T_NL only where they can end a statement: inside ( or [ they are
 * whitespace, and after a token that needs a continuation they are skipped. */
#include "common.h"

VecTok toks;
VecU32 tok_val;
VecU64 nums;

/* ---- words: the keywords, the names of tokens, what completion offers ---- */
static const char *kw_names[] = {
	"fn", "let", "mut", "set", "own", "if", "then", "else", "as", "loop", "while",
	"for", "in", "break", "continue", "return", "struct", "enum", "import", "pub",
	"extern", "and", "or", "not", "orelse", "true", "false", "none",
	"int", "uint", "usize", "isize", "i8", "i16", "i32", "i64",
	"u8", "u16", "u32", "u64", "f32", "f64", "bool",
};
static const char *punct_names[] = {
	"end of file", "newline", "name", "type name", "integer", "float", "string", "byte", "directive", "string", "string", "string",
	"(", ")", "[", "]", "{", "}", ",", ".", ":", "::", ";", "=>", "->", "+", "-", "*", "/", "%",
	"==", "!=", "<", "<=", ">", ">=", "=", "+=", "-=", "*=", "/=", "&", "|", "^", "<<", ">>", "..", "..=", "?", "~", "error",
};
/* What an editor's completion offers besides the keywords: words only the parser knows, and the
 * directives a program writes. test/lsp.sh checks the directives against parse.c. */
static const char *extra_words[] = {
	"error", "use",
	"#alloc", "#bitcast", "#block", "#build", "#c_source", "#caller_location", "#cast", "#debugger", "#decl", "#impl", "#dump", "#embed",
	"#enum_count", "#export", "#framework", "#js_source", "#library", "#link", "#packed", "#sizeof", "#tag", "#text", "#typeid", "#uint_for_bits", "#unsafe",
};
#define N_KEYWORDS (T_COUNT - T_KW_FIRST)
/* tok_name and word_name index these by token number: a missing or extra spelling is a compile error. The array
   size goes negative on a mismatch, which every C99 compiler, MSVC included, rejects. */
typedef char kw_names_cover_keywords[(int)(sizeof kw_names / sizeof kw_names[0]) == N_KEYWORDS ? 1 : -1];
typedef char punct_names_cover_punctuation[(int)(sizeof punct_names / sizeof punct_names[0]) == T_KW_FIRST ? 1 : -1];
#define N_EXTRA ((int)(sizeof extra_words / sizeof extra_words[0]))
int word_count(void) { return N_KEYWORDS + N_EXTRA; }
const char *word_name(int i) { return i < N_KEYWORDS ? kw_names[i] : extra_words[i - N_KEYWORDS]; }
const char *tok_name(int k) {
	if (k >= T_KW_FIRST && k < T_COUNT) return kw_names[k - T_KW_FIRST];
	if (k < T_KW_FIRST) return punct_names[k];
	return "?";
}

static StrId kw_ids[T_COUNT - T_KW_FIRST];
static int kw_ready;
static u8 *kw_kind; static u32 kw_kind_n;   /* by StrId: the keyword's token kind, 0 for a name; one load per identifier */

void lex_reset(void) { toks.n = 0; tok_val.n = 0; nums.n = 0; }

/* ---- the newline rule, character classes, escapes ---- */
/* Tokens after which a newline does not end the statement. */
static int continues(int k) {
	switch (k) {
	case T_NL: case T_COMMA: case T_LPAREN: case T_LBRACK: case T_LBRACE: case T_FATARROW: case T_EQ:
	case T_DOT: case T_COLONCOLON: case T_THEN: case T_ELSE: case T_IN: case T_AS: case T_ORELSE:
	case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT: case T_EQEQ: case T_NE:
	case T_LT: case T_LE: case T_GT: case T_GE: case T_PLUSEQ: case T_MINUSEQ: case T_STAREQ:
	case T_SLASHEQ: case T_AMP: case T_PIPE: case T_CARET: case T_SHL: case T_SHR: case T_DOTDOT: case T_DOTDOTEQ:
	case T_AND: case T_OR: case T_ARROW: case T_SEMI: case T_COLON:
		return 1;
	}
	return 0;
}

static int is_ident(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
/* the value of c as a digit in base (2, 8, 10 or 16), or -1 */
static int digit_of(char c, int base) {
	int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
	return d < base ? d : -1;
}
#define I1(c) [c] = 1
static const u8 ident_byte[256] = {   /* 1: is_ident, as a table for the lexer's name loop; 2: a byte skip_raw_body stops at */
	I1('_'), I1('0'), I1('1'), I1('2'), I1('3'), I1('4'), I1('5'), I1('6'), I1('7'), I1('8'), I1('9'),
	I1('a'), I1('b'), I1('c'), I1('d'), I1('e'), I1('f'), I1('g'), I1('h'), I1('i'), I1('j'), I1('k'), I1('l'), I1('m'),
	I1('n'), I1('o'), I1('p'), I1('q'), I1('r'), I1('s'), I1('t'), I1('u'), I1('v'), I1('w'), I1('x'), I1('y'), I1('z'),
	I1('A'), I1('B'), I1('C'), I1('D'), I1('E'), I1('F'), I1('G'), I1('H'), I1('I'), I1('J'), I1('K'), I1('L'), I1('M'),
	I1('N'), I1('O'), I1('P'), I1('Q'), I1('R'), I1('S'), I1('T'), I1('U'), I1('V'), I1('W'), I1('X'), I1('Y'), I1('Z'),
	['/'] = 2, ['"'] = 2, ['{'] = 2, ['}'] = 2,   /* what skip_raw_body stops at */
};
#undef I1

static int hex_val(char h) { return h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1; }

/* \uXXXX and \UXXXXXXXX, as Go writes them: the code point, or -1 after an error */
static int decode_code_point(const char *s, u32 *i, u32 n, u32 tokidx, int digits) {
	int v = 0;
	for (int k = 0; k < digits; k++) {
		int h = *i < n ? hex_val(s[*i]) : -1;
		if (h < 0) { error_at(tokidx, "\\%c needs %d hexadecimal digits", digits == 4 ? 'u' : 'U', digits); return -1; }
		v = v * 16 + h; (*i)++;
	}
	if ((v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) { error_at(tokidx, "\\%c%0*X is not a code point", digits == 4 ? 'u' : 'U', digits, v); return -1; }
	return v;
}

/* a byte, or with *cp set a code point from \u or \U */
static int decode_escape(const char *s, u32 *i, u32 n, u32 tokidx, int *cp) {
	char c = s[*i];
	(*i)++;
	*cp = 0;
	switch (c) {
	case 'u': case 'U': { int v = decode_code_point(s, i, n, tokidx, c == 'u' ? 4 : 8); *cp = v >= 0; return v >= 0 ? v : 0; }
	case 'n': return '\n'; case 't': return '\t'; case 'r': return '\r'; case '0': return 0;
	case '\\': return '\\'; case '"': return '"'; case '\'': return '\''; case '$': return '$';
	case 'x': {
		int v = 0;
		for (int k = 0; k < 2 && *i < n; k++) {
			char h = s[*i]; (*i)++;
			v = v * 16 + (h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0);
		}
		return v;
	}
	}
	error_at(tokidx, "unknown escape \\%c", c);
	return c;
}

/* ---- characters the language has no use for ---- */
/* &&, || or !: C's spelling, reported and taken as the word, so the checker runs in the same pass */
static COLD void c_spelling(u32 start, u32 end, const char *word) {
	const char *s = mods.v[toks.v[toks.n - 1].mod].src;
	error_at(toks.n - 1, "there is no %.*s: write %s", (int)(end - start), s + start, word);
	n_repaired++;
}

/* A character the language has no use for, at start: one error, the character quoted whole when it takes
 * several bytes, a byte that starts none shown in hex. Where lexing goes on. Cold: off the lexer's loop. */
static COLD u32 bad_char(u32 mi, const char *s, u32 n, u32 start) {
	Tok t_ = {T_EOF, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
	u8 b = (u8)s[start];
	u32 len = b >= 0xF0 && b < 0xF8 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
	int whole = start + len <= n;
	for (u32 j = 1; j < len && whole; j++) whole = ((u8)s[start + j] & 0xC0) == 0x80;
	if (b < 0x80 && b >= 0x20) error_at(toks.n - 1, "unexpected character '%c'", (char)b);
	else if (b >= 0xC0 && whole) error_at(toks.n - 1, "unexpected character '%.*s'", (int)len, s + start);
	else { error_at(toks.n - 1, "unexpected byte 0x%02x", b); len = 1; }
	toks.n--; tok_val.n--;
	return start + len;
}

/* ---- lazy std: function bodies skipped until first used ---- */
/* Lazy std: the bytes of a function body from the { at i, skipped without tokens: strings, ${ } in them, raw
   strings, byte literals and comments are stepped over so a brace in them does not count. The index after the
   matching }, or 0 when the body must be lexed now (it holds a use, or the bytes do not close). */
static u32 skip_raw_body(const char *s, u32 i, u32 n) {
	int depth = 0, istr[64], is = 0;   /* istr: the brace depth at each open ${, inside a string */
	while (i < n) {
		char c = s[i];
		u8 k = ident_byte[(u8)c];   /* 0: nothing to see, 1: a name or number, read whole, 2: / " { } */
		if (!k) { i++; continue; }
		if (k == 1) {
			if (c == 'c' && i + 1 < n && s[i + 1] == '\'') {
				i += 2;
				while (i < n && s[i] != '\'' && s[i] != '\n') i += s[i] == '\\' ? 2 : 1;
				i++; continue;
			}
			if (c == 'u' && i + 3 < n && s[i + 1] == 's' && s[i + 2] == 'e' && s[i + 3] == ' ') return 0;
			i++;
			while (i < n && ident_byte[(u8)s[i]] == 1) i++;
			continue;
		}
		if (c == '/' && i + 1 < n && s[i + 1] == '/') { const char *e = memchr(s + i, '\n', n - i); if (!e) return 0; i = (u32)(e - s); continue; }
		if (c == '"' && i + 2 < n && s[i + 1] == '"' && s[i + 2] == '"') {
			i += 3;
			while (i + 2 < n && !(s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"')) i++;
			if (i + 2 >= n) return 0;
			i += 3; continue;
		}
		if (c == '"') {
		string:
			i++;
			while (i < n && s[i] != '"' && s[i] != '\n') {
				if (s[i] == '\\') { i += 2; continue; }
				if (s[i] == '$' && i + 1 < n && s[i + 1] == '{') { if (is == 64) return 0; istr[is++] = depth; depth++; i += 2; goto code; }
				i++;
			}
			if (i >= n || s[i] != '"') return 0;
			i++; continue;
		}
	code:
		if (s[i] == '{') depth++;
		else if (s[i] == '}') {
			depth--;
			if (is && depth == istr[is - 1]) { is--; goto string; }   /* the } of a ${: back into the string */
			if (depth == 0) return i + 1;
		}
		i++;
	}
	return 0;
}

static int lex_span(u32 mi, u32 from, u32 to, int whole);
static u32 span_first;   /* the first token of the span being lexed: a global, so the hot loop keeps no register for it */
int lex_module(u32 mi) { return lex_span(mi, 0, mods.v[mi].src_len, 1); }

/* the body skipped at tok, lexed now: its tokens go at the end, then a newline and an end of file */
u32 lex_lazy_body(u32 tok) {
	u32 first = toks.n;
	u32 mi = toks.v[tok].mod, off = toks.v[tok].off;
	u32 end = skip_raw_body(mods.v[mi].src, off, mods.v[mi].src_len);
	lex_span(mi, off, end, 0);
	return first;
}
/* a bracket past MAX_NEST: where the tokens end, once the file is lexed. Out of the lexer's loop, which a jump
   to the cut from inside it slows by half a percent */
static COLD NOINLINE void lex_too_deep(Module *m) { if (!m->too_deep) m->too_deep = toks.n + 1; }
/* the tokens from the deep bracket on are dropped: the parser meets the file's end there and reports nothing more */
static COLD NOINLINE void lex_cut(Module *m, u32 mi) {
	u32 at = m->too_deep - 1;
	toks.n = at; tok_val.n = at;
	Tok nl = {T_NL, 0, (u16)mi, at ? toks.v[at - 1].off : 0};
	vpush(toks, nl); vpush(tok_val, 0);
	error_at(toks.n - 1, "nesting deeper than %d levels is not supported: split it into functions or locals", MAX_NEST);
}


/* ---- the lexer: one span of a module ---- */
static int lex_span(u32 mi, u32 from, u32 to, int whole) {
	if (!kw_ready) {
		for (int k = T_KW_FIRST; k < T_COUNT; k++) {
			StrId id = kw_ids[k - T_KW_FIRST] = intern_c(kw_names[k - T_KW_FIRST]);
			if (id >= kw_kind_n) { u32 n2 = id + 64; kw_kind = xrealloc(kw_kind, n2); memset(kw_kind + kw_kind_n, 0, n2 - kw_kind_n); kw_kind_n = n2; }
			kw_kind[id] = (u8)k;
		}
		kw_ready = 1;
	}
	Module *m = &mods.v[mi];
	const char *s = m->src;
	u32 n = to, i = from;   /* i is never address-taken, so it stays in a register: the escapes take a copy */
	char stack[MAX_NEST]; int sp = 0;  /* open brackets; '$' is an open ${ in a string */
	u32 piece_from = 0; int piece_head = 0;   /* the string piece being scanned: where it starts, and whether it opened the literal */
	span_first = toks.n;
	if (whole) m->tok_first = toks.n;
	int lazy_on = whole && parse_lazy_std && m->is_std, fn_pending = 0;   /* lazy std: fn seen at the top, its { not yet */
	int last = T_NL;
	static VEC(char) sb;   /* the text of the string literal being read; kept from file to file */
#define EMIT(k, o, v) do { Tok t_ = {(u8)(k), 0, (u16)mi, (o)}; vpush(toks, t_); vpush(tok_val, (v)); last = (k); } while (0)
	while (i < n) {
		char c = s[i];
		if (c == '\n') {
			if (sp && stack[sp - 1] == '$') {
				Tok t_ = {T_STR, 0, (u16)mi, i}; vpush(toks, t_); vpush(tok_val, 0);
				error_at(toks.n - 1, "a ${ in a string is not closed on its line");
				toks.n--; tok_val.n--; sp--;
			}
			if (!continues(last) && (sp == 0 || stack[sp - 1] == '{')) EMIT(T_NL, i, 0);
			fn_pending = 0;
			i++; continue;
		}
		if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
		if (c == '/' && i + 1 < n && s[i + 1] == '/') { const char *e = memchr(s + i, '\n', n - i); i = e ? (u32)(e - s) : n; continue; }
		u32 start = i;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
			if (c == 'c' && i + 1 < n && s[i + 1] == '\'') {
				i += 2;
				u32 tk = toks.n;
				int v;
				if (i < n && s[i] == '\\') {
					u32 at = i + 1; int cp; v = decode_escape(s, &at, n, tk, &cp); i = at;
					if (cp && v >= 0x80) {
						Tok t_ = {T_CHAR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
						error_at(toks.n - 1, "not a single byte");
						toks.n--; tok_val.n--;
					}
				}
				else {
					v = (u8)s[i]; i++;
					if (v >= 0x80) {
						Tok t_ = {T_CHAR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
						error_at(toks.n - 1, "not a single byte");
						toks.n--; tok_val.n--;
						while (i < n && s[i] != '\'') i++;
					}
				}
				if (i >= n || s[i] != '\'') {
					Tok t_ = {T_CHAR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
					error_at(toks.n - 1, "not a single byte");
					toks.n--; tok_val.n--;
					while (i < n && s[i] != '\'' && s[i] != '\n') i++;
				}
				i++;
				u64 bits = (u64)v; vpush(nums, bits);
				EMIT(T_CHAR, start, nums.n - 1);
				continue;
			}
			u32 fh = 2166136261u;   /* FNV-1a as intern hashes, while reading */
			const u8 *p = (const u8 *)s + i, *end = (const u8 *)s + n;
			/* A capital start names a type, unless there is no lowercase letter and at
			   least two capital letters: that is a constant. Digits and underscores do
			   not count, so T, F1, A4 and V2 are types and MAX, KEY_F1 are constants. */
			int kind = T_IDENT;
			if (c >= 'A' && c <= 'Z') {
				int lower = 0, caps = 0;
				for (; p < end && ident_byte[*p] == 1; p++) {
					lower |= *p >= 'a' && *p <= 'z'; caps += *p >= 'A' && *p <= 'Z';
					fh = (fh ^ *p) * 16777619u;
				}
				kind = (lower || caps < 2) ? T_TIDENT : T_IDENT;
			} else for (; p < end && ident_byte[*p] == 1; p++) fh = (fh ^ *p) * 16777619u;
			i = (u32)(p - (const u8 *)s);
			StrId id = intern_hashed(s + start, i - start, fh);
			if (kind == T_IDENT && id < kw_kind_n && kw_kind[id]) { kind = kw_kind[id]; if (kind == T_FN && lazy_on && sp == 0) fn_pending = 1; }
			/* a line that starts with then continues the if above: a long condition, then the arm on the next line */
			if (kind == T_THEN && last == T_NL && toks.n > m->tok_first + 1 && s[toks.v[toks.n - 1].off] == '\n') {
				toks.n--; tok_val.n--; last = toks.v[toks.n - 1].kind;
			}
			EMIT(kind, start, id);
			continue;
		}
		if (c >= '0' && c <= '9') {
			int is_float = 0, too_big = 0, bad_sep = 0, no_digit = 0;
			char bad_digit = 0;
			u64 v = 0;
			if (c == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'b' || s[i + 1] == 'o')) {
				int base = s[i + 1] == 'x' ? 16 : s[i + 1] == 'o' ? 8 : 2, digits = 0;
				i += 2;
				while (i < n && (is_ident(s[i]))) {
					char h = s[i];
					/* a _ goes between two digits: not right after the prefix, not doubled, not last */
					if (h == '_') { if (!digits || i + 1 >= n || digit_of(s[i + 1], base) < 0) bad_sep = 1; i++; continue; }
					int d = digit_of(h, base);
					if (d < 0) break;
					if (v > (UINT64_MAX - (u64)d) / (u64)base) too_big = 1;
					v = v * base + d; i++; digits++;
				}
				if (!digits && !bad_sep) no_digit = 1;
				/* 0b12 or 0o78: take the stray decimal digits in, so the error names them */
				else if (base < 16 && i < n && s[i] >= '0' && s[i] <= '9') { bad_digit = s[i]; while (i < n && s[i] >= '0' && s[i] <= '9') i++; }
			} else {
				char buf[128]; int bl = 0;
				/* digits with _ between them; a _ not followed by a digit is doubled, last, or before . or e */
				#define DEC_DIGITS() while (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '_')) { \
					if (s[i] == '_') { if (i + 1 >= n || s[i + 1] < '0' || s[i + 1] > '9') bad_sep = 1; } \
					else if (bl < 120) buf[bl++] = s[i]; \
					i++; }
				DEC_DIGITS();
				if (i + 1 < n && s[i] == '.' && s[i + 1] >= '0' && s[i + 1] <= '9') {
					is_float = 1; buf[bl++] = s[i++];
					DEC_DIGITS();
				}
				if (i < n && (s[i] == 'e' || s[i] == 'E') && i + 1 < n &&
					((s[i + 1] >= '0' && s[i + 1] <= '9') ||
					((s[i + 1] == '-' || s[i + 1] == '+') && i + 2 < n && s[i + 2] >= '0' && s[i + 2] <= '9'))) {
					is_float = 1; buf[bl++] = s[i++];
					if (s[i] == '-' || s[i] == '+') buf[bl++] = s[i++];
					DEC_DIGITS();
				}
				#undef DEC_DIGITS
				buf[bl] = 0;
				if (is_float) { double d = strtod(buf, NULL); memcpy(&v, &d, 8); }
				else {
					/* digit by digit, so a literal past u64 is caught instead of saturated */
					for (int k = 0; buf[k]; k++) {
						u64 d = (u64)(buf[k] - '0');
						if (v > (UINT64_MAX - d) / 10) too_big = 1;
						v = v * 10 + d;
					}
				}
			}
			vpush(nums, v);
			EMIT(is_float ? T_FLOAT : T_INT, start, nums.n - 1);
			if (bad_sep) error_at(toks.n - 1, "a _ in a number goes between two digits");
			else if (no_digit) error_at(toks.n - 1, "%.*s needs a digit after it", (int)(i - start), s + start);
			else if (bad_digit) error_at(toks.n - 1, "%c is not %s digit", bad_digit, s[start + 1] == 'b' ? "a binary" : "an octal");
			else if (too_big) error_at(toks.n - 1, "%.*s does not fit u64", (int)(i - start), s + start);
			continue;
		}
		if (c == '"' && i + 2 < n && s[i + 1] == '"' && s[i + 2] == '"') {
			/* a raw string: verbatim up to the closing triple quote, newlines included,
			   without the newline right after the opening quotes. A \r before a \n is dropped,
			   so a file checked out with CRLF line ends gives the same text */
			i += 3;
			if (i + 1 < n && s[i] == '\r' && s[i + 1] == '\n') i++;
			if (i < n && s[i] == '\n') i++;
			u32 from = i;
			while (i + 2 < n && !(s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"')) i++;
			if (i + 2 >= n) {
				Tok t_ = {T_STR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
				error_at(toks.n - 1, "unterminated raw string, close it with \"\"\"");
				toks.n--; tok_val.n--; i = n; continue;
			}
			/* the closing quotes alone on their line: their indentation comes off every line, and neither that line
			   nor the newline before it is text */
			u32 ind = i;
			while (ind > from && (s[ind - 1] == ' ' || s[ind - 1] == '\t')) ind--;
			if (ind == from ? from > start + 3 : s[ind - 1] == '\n') {
				u32 w = i - ind;
				sb.n = 0;
				for (u32 at = from; at < ind;) {
					u32 nl = at;
					while (nl < ind && s[nl] != '\n') nl++;
					u32 eol = nl > at && nl < ind && s[nl - 1] == '\r' ? nl - 1 : nl;   /* the line's text, without a \r */
					u32 k = 0;
					if (at != start + 3) {   /* text on the opening line itself is kept as written */
						while (k < w && at + k < eol && s[at + k] == s[ind + k]) k++;
						if (k < w) {
							u32 b = at; while (b < eol && (s[b] == ' ' || s[b] == '\t')) b++;
							if (b < eol) {
								Tok t_ = {T_STR, 0, (u16)mi, b}; vpush(toks, t_); vpush(tok_val, 0);
								error_at(toks.n - 1, "this line is indented less than the closing \"\"\" of its raw string");
								toks.n--; tok_val.n--;
							}
							k = eol - at;   /* blank or wrong: nothing of it kept but its newline */
						}
					}
					for (u32 c2 = at + k; c2 < eol; c2++) vpush(sb, s[c2]);
					if (nl + 1 < ind) vpush(sb, '\n');
					at = nl + 1;
				}
				EMIT(T_STR, start, intern(sb.v ? sb.v : "", sb.n));
			} else {
				sb.n = 0;
				for (u32 c2 = from; c2 < i; c2++) if (!(s[c2] == '\r' && c2 + 1 < i && s[c2 + 1] == '\n')) vpush(sb, s[c2]);
				EMIT(T_STR, start, intern(sb.v ? sb.v : "", sb.n));
			}
			i += 3;
			continue;
		}
		if (c == '"') {
			i++;
			piece_from = start; piece_head = 1;
		scan_string:
			sb.n = 0;
			u32 tk = toks.n;
			while (i < n && s[i] != '"') {
				if (s[i] == '\n') break;
				if (s[i] == '$' && i + 1 < n && s[i + 1] == '{') {
					/* "a ${x} b": the text so far is a piece, the expression is lexed as code until the } closes it */
					EMIT(piece_head ? T_STR_HEAD : T_STR_MID, piece_from, intern(sb.v ? sb.v : "", sb.n));
					if (sp < MAX_NEST) stack[sp++] = '$'; else lex_too_deep(m);
					i += 2;
					goto next_token;
				}
				if (s[i] == '\\') {
					u32 at = i + 1; int cp; int e = decode_escape(s, &at, n, tk ? tk - 1 : 0, &cp); i = at;
					if (!cp || e < 0x80) vpush(sb, (char)e);
					else {   /* the code point as UTF-8 */
						int nb = e < 0x800 ? 2 : e < 0x10000 ? 3 : 4;
						vpush(sb, (char)((0xF00 >> nb) | (e >> (6 * (nb - 1)))));
						for (int k = nb - 2; k >= 0; k--) vpush(sb, (char)(0x80 | ((e >> (6 * k)) & 0x3F)));
					}
				}
				else { vpush(sb, s[i]); i++; }
			}
			if (i >= n || s[i] != '"') {
				Tok t_ = {T_STR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
				if (!m->too_deep) error_at(toks.n - 1, "unterminated string");   /* past a cut the brackets are not tracked */
				toks.n--; tok_val.n--;
			}
			i++;
			EMIT(piece_head ? T_STR : T_STR_TAIL, piece_from, intern(sb.v ? sb.v : "", sb.n));
			continue;
		}
		if (c == '\'') {
			Tok t_ = {T_CHAR, 0, (u16)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
			error_at(toks.n - 1, "write c'a' for a byte or \"a\" for a Str");
			toks.n--; tok_val.n--;
			i++; while (i < n && s[i] != '\'' && s[i] != '\n') i++;
			if (i < n && s[i] == '\'') i++;
			continue;
		}
		if (c == '#') {
			i++;
			while (i < n && is_ident(s[i])) i++;
			EMIT(T_DIRECTIVE, start, intern(s + start, i - start));
			
			continue;
		}
		if (c == '/' && i + 1 < n && s[i + 1] == '*') {
			EMIT(T_NL, start, 0);
			error_at(toks.n - 1, "only // comments are supported; replace /* ... */ with // comments");
			i += 2;
			while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
			i = i + 1 < n ? i + 2 : n;
			continue;
		}
		int k = -1;
		char d = i + 1 < n ? s[i + 1] : 0;
		switch (c) {
		case '(': k = T_LPAREN; if (sp < MAX_NEST) stack[sp++] = '('; else lex_too_deep(m); break;
		case '[': k = T_LBRACK; if (sp < MAX_NEST) stack[sp++] = '['; else lex_too_deep(m); break;
		case '{':
			if (fn_pending && sp == 0) {   /* lazy std: { and } stand for the body, lexed at its first use */
				u32 end = skip_raw_body(s, i, n);
				fn_pending = 0;
				if (end) { EMIT(T_LBRACE, start, 1); EMIT(T_RBRACE, end - 1, 0); i = end; goto next_token; }
			}
			k = T_LBRACE; if (sp < MAX_NEST) stack[sp++] = '{'; else lex_too_deep(m); break;
		case ')': k = T_RPAREN; if (sp) sp--; break;
		case ']': k = T_RBRACK; if (sp) sp--; break;
		case '}':
			if (sp && stack[sp - 1] == '$') { sp--; piece_from = i; piece_head = 0; i++; goto scan_string; }   /* back into the string */
			k = T_RBRACE; if (sp) sp--;
			if (last != T_NL && last != T_LBRACE && last != T_SEMI) EMIT(T_NL, i, 0);
			break;
		case ',': k = T_COMMA; break;
		case ';': k = T_SEMI; break;
		case '?': k = T_QUESTION; break;
		case '~': k = T_TILDE; break;
		case '.':
			/* a line that starts with .name continues the statement: a chain written one call a line */
			if (last == T_NL && d != '.' && toks.n > m->tok_first + 1 && s[toks.v[toks.n - 1].off] == '\n') {
				toks.n--; tok_val.n--; last = toks.v[toks.n - 1].kind;
			}
			if (d == '.') { k = T_DOTDOT; i++; if (i + 1 < n && s[i + 1] == '=') { k = T_DOTDOTEQ; i++; } } else k = T_DOT; break;
		case ':': if (d == ':') { k = T_COLONCOLON; i++; } else k = T_COLON; break;
		case '=': if (d == '>') { k = T_FATARROW; i++; } else if (d == '=') { k = T_EQEQ; i++; } else k = T_EQ; break;
		case '-': if (d == '>') { k = T_ARROW; i++; } else if (d == '=') { k = T_MINUSEQ; i++; } else k = T_MINUS; break;
		case '+': if (d == '=') { k = T_PLUSEQ; i++; } else k = T_PLUS; break;
		case '*': if (d == '=') { k = T_STAREQ; i++; } else k = T_STAR; break;
		case '/': if (d == '=') { k = T_SLASHEQ; i++; } else k = T_SLASH; break;
		case '%': k = T_PERCENT; break;
		case '!': if (d == '=') { k = T_NE; i++; } else { i++; EMIT(T_NOT, start, 0); c_spelling(start, i, "not"); goto next_token; } break;
		case '<': if (d == '=') { k = T_LE; i++; } else if (d == '<') { k = T_SHL; i++; } else k = T_LT; break;
		case '>': if (d == '=') { k = T_GE; i++; } else if (d == '>') { k = T_SHR; i++; } else k = T_GT; break;
		case '&': if (d == '&') { i += 2; EMIT(T_AND, start, 0); c_spelling(start, i, "and"); goto next_token; } k = T_AMP; break;
		case '|': if (d == '|') { i += 2; EMIT(T_OR, start, 0); c_spelling(start, i, "or"); goto next_token; } k = T_PIPE; break;
		case '^': k = T_CARET; break;
		}
		i++;
		if (k < 0) {
			i = bad_char(mi, s, n, start);
			continue;
		}
		EMIT(k, start, 0);
	next_token:;
	}
	/* too_deep stays set on the module: a body lexed lazily later cuts only at a bracket of its own span */
	if (UNLIKELY(m->too_deep) && m->too_deep - 1 >= span_first) lex_cut(m, mi);
	if (last != T_NL) EMIT(T_NL, n, 0);
	EMIT(T_EOF, n, 0);
	if (whole) m->tok_end = toks.n;
	return 0;
#undef EMIT
}
