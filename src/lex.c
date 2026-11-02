/* The lexer. One pass over a module's bytes, appending to the global token array.
 * Newlines become T_NL only where they can end a statement: inside ( or [ they are
 * whitespace, and after a token that needs a continuation they are skipped. */
#include "common.h"

VecTok toks;
VecU32 tok_val;
VecU64 nums;

static const char *kw_names[] = {
	"fn", "let", "mut", "set", "own", "if", "then", "else", "as", "loop", "while",
	"for", "in", "break", "continue", "return", "struct", "enum", "error", "import", "pub",
	"extern", "arena", "and", "or", "not", "orelse", "true", "false",
	"int", "uint", "usize", "isize", "i8", "i16", "i32", "i64",
	"u8", "u16", "u32", "u64", "f32", "f64", "bool",
};
static const char *punct_names[] = {
	"end of file", "newline", "name", "type name", "integer", "float", "string", "byte", "directive", "string", "string", "string",
	"(", ")", "[", "]", "{", "}", ",", ".", ":", "::", ";", "=>", "->", "+", "-", "*", "/", "%",
	"==", "!=", "<", "<=", ">", ">=", "=", "+=", "-=", "*=", "/=", "&", "|", "^", "<<", ">>", "..", "..=", "?", "~",
};
const char *tok_name(int k) {
	if (k >= T_KW_FIRST && k < T_COUNT) return kw_names[k - T_KW_FIRST];
	if (k < T_KW_FIRST) return punct_names[k];
	return "?";
}

static StrId kw_ids[T_COUNT - T_KW_FIRST];
static int kw_ready;
static u8 *kw_kind; static u32 kw_kind_n;   /* by StrId: the keyword's token kind, 0 for a name; one load per identifier */

void lex_reset(void) { toks.n = 0; tok_val.n = 0; nums.n = 0; }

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

/* A character the language has no use for, at start: one error, the character quoted whole when it takes
 * several bytes, a byte that starts none shown in hex. Where lexing goes on. Cold: off the lexer's loop. */
/* &&, || or !: C's spelling, reported and taken as the word, so the checker runs in the same pass */
static __attribute__((cold, noinline)) void c_spelling(u32 start, u32 end, const char *word) {
	const char *s = mods.v[toks.v[toks.n - 1].mod].src;
	error_at(toks.n - 1, "there is no %.*s: write %s", (int)(end - start), s + start, word);
	n_repaired++;
}

static __attribute__((cold, noinline)) u32 bad_char(u32 mi, const char *s, u32 n, u32 start) {
	Tok t_ = {T_EOF, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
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

extern int parse_lazy_std;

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
int lex_module(u32 mi) { return lex_span(mi, 0, mods.v[mi].src_len, 1); }

/* the body skipped at tok, lexed now: its tokens go at the end, then a newline and an end of file */
u32 lex_lazy_body(u32 tok) {
	u32 first = toks.n;
	u32 mi = toks.v[tok].mod, off = toks.v[tok].off;
	u32 end = skip_raw_body(mods.v[mi].src, off, mods.v[mi].src_len);
	lex_span(mi, off, end, 0);
	return first;
}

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
	u32 n = to, i = from;
	char stack[256]; int sp = 0;  /* open brackets; '$' is an open ${ in a string */
	u32 piece_from = 0; int piece_head = 0;   /* the string piece being scanned: where it starts, and whether it opened the literal */
	if (whole) m->tok_first = toks.n;
	int lazy_on = whole && parse_lazy_std && m->is_std, fn_pending = 0;   /* lazy std: fn seen at the top, its { not yet */
	int last = T_NL;
	VEC(char) sb = {0};
#define EMIT(k, o, v) do { Tok t_ = {(u8)(k), 0, (uint16_t)mi, (o)}; vpush(toks, t_); vpush(tok_val, (v)); last = (k); } while (0)
	while (i < n) {
		char c = s[i];
		if (c == '\n') {
			if (sp && stack[sp - 1] == '$') { Tok t_ = {T_STR, 0, (uint16_t)mi, i}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "a ${ in a string is not closed on its line"); toks.n--; tok_val.n--; sp--; }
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
					i++; int cp; v = decode_escape(s, &i, n, tk, &cp);
					if (cp && v >= 0x80) { Tok t_ = {T_CHAR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "not a single byte"); toks.n--; tok_val.n--; }
				}
				else { v = (u8)s[i]; i++; if (v >= 0x80) { Tok t_ = {T_CHAR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "not a single byte"); toks.n--; tok_val.n--; while (i < n && s[i] != '\'') i++; } }
				if (i >= n || s[i] != '\'') { Tok t_ = {T_CHAR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "not a single byte"); toks.n--; tok_val.n--; while (i < n && s[i] != '\'' && s[i] != '\n') i++; }
				i++;
				u64 bits = (u64)v; vpush(nums, bits);
				EMIT(T_CHAR, start, nums.n - 1);
				continue;
			}
			u32 fh = 2166136261u;   /* FNV-1a as intern hashes, while reading */
			while (i < n && ident_byte[(u8)s[i]] == 1) { fh = (fh ^ (u8)s[i]) * 16777619u; i++; }
			StrId id = intern_hashed(s + start, i - start, fh);
			/* A capital start names a type, unless there is no lowercase letter and at
			   least two capital letters: that is a constant. Digits and underscores do
			   not count, so T, F1, A4 and V2 are types and MAX, KEY_F1 are constants. */
			int kind = T_IDENT;
			if (c >= 'A' && c <= 'Z') {
				int lower = 0, caps = 0;
				for (u32 k = start; k < i; k++) { if (s[k] >= 'a' && s[k] <= 'z') lower = 1; else if (s[k] >= 'A' && s[k] <= 'Z') caps++; }
				kind = (lower || caps < 2) ? T_TIDENT : T_IDENT;
			}
			if (kind == T_IDENT && id < kw_kind_n && kw_kind[id]) { kind = kw_kind[id]; if (kind == T_FN && lazy_on && sp == 0) fn_pending = 1; }
			EMIT(kind, start, id);
			continue;
		}
		if (c >= '0' && c <= '9') {
			int is_float = 0, too_big = 0;
			u64 v = 0;
			if (c == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'b' || s[i + 1] == 'o')) {
				int base = s[i + 1] == 'x' ? 16 : s[i + 1] == 'o' ? 8 : 2;
				i += 2;
				while (i < n && (is_ident(s[i]))) {
					char h = s[i];
					if (h == '_') { i++; continue; }
					int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 99;
					if (d >= base) break;
					if (v > (UINT64_MAX - (u64)d) / (u64)base) too_big = 1;
					v = v * base + d; i++;
				}
			} else {
				char buf[128]; int bl = 0;
				while (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '_')) { if (s[i] != '_' && bl < 120) buf[bl++] = s[i]; i++; }
				if (i + 1 < n && s[i] == '.' && s[i + 1] >= '0' && s[i + 1] <= '9') {
					is_float = 1; buf[bl++] = s[i++];
					while (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '_')) { if (s[i] != '_' && bl < 120) buf[bl++] = s[i]; i++; }
				}
				if (i < n && (s[i] == 'e' || s[i] == 'E') && i + 1 < n && ((s[i + 1] >= '0' && s[i + 1] <= '9') || ((s[i + 1] == '-' || s[i + 1] == '+') && i + 2 < n && s[i + 2] >= '0' && s[i + 2] <= '9'))) {
					is_float = 1; buf[bl++] = s[i++];
					if (s[i] == '-' || s[i] == '+') buf[bl++] = s[i++];
					while (i < n && s[i] >= '0' && s[i] <= '9') { if (bl < 120) buf[bl++] = s[i]; i++; }
				}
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
			if (too_big) error_at(toks.n - 1, "%.*s does not fit u64", (int)(i - start), s + start);
			continue;
		}
		if (c == '"' && i + 2 < n && s[i + 1] == '"' && s[i + 2] == '"') {
			/* a raw string: verbatim up to the closing triple quote, newlines included,
			   without the newline right after the opening quotes */
			i += 3;
			if (i < n && s[i] == '\n') i++;
			u32 from = i;
			while (i + 2 < n && !(s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"')) i++;
			if (i + 2 >= n) { Tok t_ = {T_STR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "unterminated raw string, close it with \"\"\""); toks.n--; tok_val.n--; i = n; continue; }
			EMIT(T_STR, start, intern(s + from, i - from));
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
					if (sp < 255) stack[sp++] = '$';
					i += 2;
					goto next_token;
				}
				if (s[i] == '\\') {
					i++; int cp; int e = decode_escape(s, &i, n, tk ? tk - 1 : 0, &cp);
					if (!cp || e < 0x80) vpush(sb, (char)e);
					else {   /* the code point as UTF-8 */
						int nb = e < 0x800 ? 2 : e < 0x10000 ? 3 : 4;
						vpush(sb, (char)((0xF00 >> nb) | (e >> (6 * (nb - 1)))));
						for (int k = nb - 2; k >= 0; k--) vpush(sb, (char)(0x80 | ((e >> (6 * k)) & 0x3F)));
					}
				}
				else { vpush(sb, s[i]); i++; }
			}
			if (i >= n || s[i] != '"') { Tok t_ = {T_STR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0); error_at(toks.n - 1, "unterminated string"); toks.n--; tok_val.n--; }
			i++;
			EMIT(piece_head ? T_STR : T_STR_TAIL, piece_from, intern(sb.v ? sb.v : "", sb.n));
			continue;
		}
		if (c == '\'') {
			Tok t_ = {T_CHAR, 0, (uint16_t)mi, start}; vpush(toks, t_); vpush(tok_val, 0);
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
		case '(': k = T_LPAREN; if (sp < 255) stack[sp++] = '('; break;
		case '[': k = T_LBRACK; if (sp < 255) stack[sp++] = '['; break;
		case '{':
			if (fn_pending && sp == 0) {   /* lazy std: { and } stand for the body, lexed at its first use */
				u32 end = skip_raw_body(s, i, n);
				fn_pending = 0;
				if (end) { EMIT(T_LBRACE, start, 1); EMIT(T_RBRACE, end - 1, 0); i = end; goto next_token; }
			}
			k = T_LBRACE; if (sp < 255) stack[sp++] = '{'; break;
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
			if (last == T_NL && d != '.' && toks.n > m->tok_first + 1 && s[toks.v[toks.n - 1].off] == '\n') { toks.n--; tok_val.n--; last = toks.v[toks.n - 1].kind; }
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
	if (last != T_NL) EMIT(T_NL, n, 0);
	EMIT(T_EOF, n, 0);
	if (whole) m->tok_end = toks.n;
	free(sb.v);
	return 0;
#undef EMIT
}
