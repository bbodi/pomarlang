/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Lints: C shapes that pomar has a stronger form for (AGENTS.md). Each is a warning that
 * names the form to write. They skip C-binding std files and vendor, and each test starts from a node kind
 * the walk is already looking at, so code without the shape pays one compare.
 * ====================================================================== */

/* a bit per token already warned about: generic instances and inline pastes check a node again. Made at the first warning */
static u8 *lint_said; static u32 lint_said_bytes;
static int lint_first(u32 tok) {
	if (tok == NONE) return 1;
	if ((tok >> 3) >= lint_said_bytes) {
		u32 bytes = (toks.n > tok ? toks.n : tok) / 8 + 1;
		lint_said = xrealloc(lint_said, bytes);
		memset(lint_said + lint_said_bytes, 0, bytes - lint_said_bytes);
		lint_said_bytes = bytes;
	}
	u8 bit = (u8)(1u << (tok & 7));
	if (lint_said[tok >> 3] & bit) return 0;
	lint_said[tok >> 3] |= bit;
	return 1;
}
static int lint_off(u32 tok) { return tok == NONE || mods.v[toks.v[tok].mod].quiet_lints; }

/* ---- pomar check --fix: the edit that answers a warning ----
   Made from tokens, only where the rewrite cannot change what the code does; everywhere else the warning stays for a
   reader. The driver applies the edits, checks the result and only then writes it. */
int lint_fix_mode;
VecLintFix lint_fixes;
static u32 lint_tok_end(u32 t) { return toks.v[t].off + tok_len(t); }
static void lint_fixes_clear(void) {
	for (u32 i = 0; i < lint_fixes.n; i++) free(lint_fixes.v[i].text);
	lint_fixes.n = 0;
}
/* text replaces the bytes from..to of tok's file; str_a and str_b: nodes that must turn out to be a Str or a String */
static COLD void lint_fix_add(u32 tok, u32 from, u32 to, char *text, u32 str_a, u32 str_b) {
	LintFix f = {toks.v[tok].mod, from, to, text, str_a, str_b};
	vpush(lint_fixes, f);
}
/* a generic's body has other types in another instance, where the same edit may mean something else */
static int lint_fix_typed(void) { return lint_fix_mode && !errors_quiet && inst_ctx == NONE && !tenv.n; }
/* A pointer to a Str is left alone: p.equal(q) compares the texts, p == q the addresses. Once all is checked, as a
   call is linted before its arguments have types */
static COLD void lint_fixes_settle(void) {
	u32 kept = 0;
	for (u32 i = 0; i < lint_fixes.n; i++) {
		LintFix f = lint_fixes.v[i];
		u32 need[2] = {f.str_a, f.str_b};
		int fine = 1;
		for (int k = 0; k < 2; k++) if (need[k] != NONE) {
			TypeId t = node_type[need[k]];
			fine &= t != NONE && (t == TYPE_STR || t == TYPE_STRING);
		}
		if (fine) lint_fixes.v[kept++] = f; else free(f.text);
	}
	lint_fixes.n = kept;
}
static int lint_one_line(u32 first, u32 last) {
	const char *src = mods.v[toks.v[first].mod].src;
	return !memchr(src + toks.v[first].off, '\n', lint_tok_end(last) - toks.v[first].off);
}
/* the ) or ] or } that closes the bracket at open, NONE without one */
static u32 lint_close_of(u32 open) {
	int depth = 0;
	for (u32 t = open; t < toks.n && toks.v[t].mod == toks.v[open].mod && toks.v[t].kind != T_EOF; t++) {
		int k = toks.v[t].kind;
		if (tk_open(t) || k == T_LBRACE) depth++;
		else if ((tk_close(t) || k == T_RBRACE) && --depth == 0) return t;
	}
	return NONE;
}
/* the first token of the chain of names, calls and indexes that ends at last: a.b(c)[i], "x", mod::f(x).
   NONE for anything else, an operator or an interpolated string */
static u32 lint_chain_start(u32 last) {
	for (u32 t = last;;) {
		while (tk_close(t)) {
			int depth = 0;
			for (;; t--) {
				if (tk_close(t)) depth++;
				else if (tk_open(t) && --depth == 0) break;
				if (!t || toks.v[t - 1].mod != toks.v[last].mod) return NONE;
			}
			int before = t ? toks.v[t - 1].kind : T_NL;
			if (before != T_IDENT && before != T_TIDENT && before != T_RPAREN && before != T_RBRACK) return t;   /* (x orelse y) */
			t--;
		}
		int k = toks.v[t].kind;
		if (k == T_STR || k == T_CHAR || k == T_INT) return t;
		if (k != T_IDENT && k != T_TIDENT) return NONE;
		if (!t || toks.v[t - 1].mod != toks.v[last].mod || (toks.v[t - 1].kind != T_DOT && toks.v[t - 1].kind != T_COLONCOLON)) return t;
		if (t < 2) return NONE;
		t -= 2;
	}
}
/* what stands before and after an expression where any operator may stand: a statement, an argument, a condition */
static int lint_opens_expr(int k) {
	return k == T_NL || k == T_SEMI || k == T_LPAREN || k == T_LBRACK || k == T_LBRACE || k == T_COMMA || k == T_EQ || k == T_FATARROW || k == T_AND ||
		k == T_OR || k == T_IF || k == T_WHILE || k == T_THEN || k == T_ELSE || k == T_RETURN || k == T_STR_HEAD || k == T_STR_MID;
}
static int lint_ends_value(int k) {
	return k == T_NL || k == T_SEMI || k == T_RPAREN || k == T_RBRACK || k == T_RBRACE || k == T_COMMA || k == T_THEN || k == T_ELSE || k == T_EOF ||
		k == T_STR_MID || k == T_STR_TAIL;
}
static int lint_ends_expr(int k) { return lint_ends_value(k) || k == T_LBRACE || k == T_AND || k == T_OR; }
/* the tokens first..last as a side of ==, in parentheses when they are more than a chain; NULL for what is no plain value */
static COLD char *lint_eq_operand(u32 first, u32 last) {
	const char *src = mods.v[toks.v[first].mod].src + toks.v[first].off;
	int len = (int)(lint_tok_end(last) - toks.v[first].off), depth = 0;
	for (u32 t = first; t <= last; t++) {
		int k = toks.v[t].kind;
		if (tk_open(t) || k == T_LBRACE) depth++;
		else if (tk_close(t) || k == T_RBRACE) depth--;
		else if (!depth && (k == T_COMMA || k == T_EQ || k == T_OWN || k == T_MUT)) return NULL;
	}
	int bare = lint_chain_start(last) == first || (toks.v[first].kind == T_STR_HEAD && toks.v[last].kind == T_STR_TAIL);
	return xfmt(bare ? "%.*s" : "(%.*s)", len, src);
}
/* a.equal(b) and equal(a, b): a == b, in parentheses beside not, == or orelse */
static COLD void lint_fix_equal(u32 n, const u32 *args) {
	u32 name = NK(n) == N_CALL ? NT(NA(n)) : NT(n), open = name + 1, first, a_last, b_first;
	if (!lint_fix_typed() || toks.v[name].kind != T_IDENT || toks.v[open].kind != T_LPAREN) return;
	u32 close = lint_close_of(open);
	if (close == NONE || close == open + 1 || !name) return;
	if (NK(n) == N_DOTCALL) {
		if (toks.v[name - 1].kind != T_DOT || name < 2) return;
		a_last = name - 2; b_first = open + 1;
		first = lint_chain_start(a_last);
	} else {
		if (NK(n) != N_CALL || toks.v[name - 1].kind == T_COLONCOLON) return;
		int depth = 0;
		u32 comma = open + 1;
		for (; comma < close; comma++) {
			int k = toks.v[comma].kind;
			if (tk_open(comma) || k == T_LBRACE) depth++;
			else if (tk_close(comma) || k == T_RBRACE) depth--;
			else if (k == T_COMMA && !depth) break;
		}
		if (comma == open + 1 || comma + 1 >= close) return;
		first = name; a_last = comma - 1; b_first = comma + 1;
	}
	if (first == NONE || !first || !lint_one_line(first, close)) return;
	int before = toks.v[first - 1].kind, after = toks.v[close + 1].kind;
	int alone = lint_opens_expr(before) && lint_ends_expr(after);
	if (!lint_opens_expr(before) && before != T_NOT && before != T_EQEQ && before != T_NE && before != T_ORELSE) return;
	if (!lint_ends_expr(after) && after != T_EQEQ && after != T_NE && after != T_ORELSE) return;
	char *left = lint_eq_operand(NK(n) == N_DOTCALL ? first : open + 1, a_last), *right = lint_eq_operand(b_first, close - 1);
	if (left && right) lint_fix_add(name, toks.v[first].off, lint_tok_end(close), xfmt(alone ? "%s == %s" : "(%s == %s)", left, right), args[0], args[1]);
	free(left); free(right);
}
/* push(&mut xs, v): mut xs.push(v), where xs is a chain of names, calls and indexes */
static COLD void lint_fix_plain(u32 n) {
	u32 name = NT(NA(n)), t = name + 1;
	if (!lint_fix_typed() || !name || toks.v[t].kind != T_LPAREN || !lint_opens_expr(toks.v[name - 1].kind)) return;
	u32 close = lint_close_of(t);
	if (close == NONE) return;
	/* mut q.pop().f() would mark f's receiver, and a block after the ) is an argument */
	int after = toks.v[close + 1].kind;
	if (after == T_DOT || after == T_LBRACK || after == T_LBRACE) return;
	t++;
	int unsafe = toks.v[t].kind == T_DIRECTIVE && !strcmp(str_of(TOKSTR(t)), "#unsafe");
	if (unsafe) t++;
	if (toks.v[t].kind == T_AMP) t++;
	if (toks.v[t].kind != T_MUT) return;
	u32 x = ++t;
	for (int depth = 0; t < close; t++) {
		int k = toks.v[t].kind;
		if (tk_open(t) || k == T_LBRACE) depth++;
		else if (tk_close(t) || k == T_RBRACE) depth--;
		else if (k == T_COMMA && !depth) break;
	}
	if (t == x || lint_chain_start(t - 1) != x || toks.v[x].kind != T_IDENT || !lint_one_line(name, t)) return;
	const char *src = mods.v[toks.v[name].mod].src;
	u32 end = t < close ? lint_tok_end(t) : toks.v[close].off;
	while (t < close && src[end] == ' ') end++;
	lint_fix_add(name, toks.v[name].off, end, xfmt("%smut %.*s.%s(", unsafe ? "#unsafe " : "",
		(int)(lint_tok_end(t - 1) - toks.v[x].off), src + toks.v[x].off, str_of(TOKSTR(name))), NONE, NONE);
}
/* drops the .as_str() whose name is the token of x; other is the other side of the comparison */
static COLD void lint_fix_as_str(u32 x, u32 other) {
	u32 name = NT(x);
	if (!lint_fix_typed() || name < 2 || toks.v[name - 1].kind != T_DOT || toks.v[name + 1].kind != T_LPAREN || toks.v[name + 2].kind != T_RPAREN) return;
	if (lint_one_line(name - 2, name + 2)) lint_fix_add(name, lint_tok_end(name - 2), lint_tok_end(name + 2), xstrdup(""), NA(x), other);
}
/* orelse { from..to }: the same without its braces, where what follows cannot join it */
static COLD void lint_fix_orelse(u32 open, u32 close, u32 from, u32 to) {
	if (!lint_fix_typed() || !lint_ends_value(toks.v[close + 1].kind) || toks.v[close - 1].kind == T_SEMI) return;
	const char *src = mods.v[toks.v[open].mod].src;
	u32 at = toks.v[open].off;
	lint_fix_add(open, at, lint_tok_end(close), xfmt("%s%.*s", at && src[at - 1] == ' ' ? "" : " ", (int)(to - from), src + from), NONE, NONE);
}
/* the import whose path is the token path: its whole line, or the import alone when a comment shares the line */
static COLD void lint_fix_import(u32 path) {
	if (!lint_fix_mode || errors_quiet || !path || toks.v[path - 1].kind != T_IMPORT) return;
	const Module *file = &mods.v[toks.v[path].mod];
	u32 from = toks.v[path - 1].off, last = toks.v[path + 1].kind == T_AS ? path + 2 : path, to = lint_tok_end(last);
	while (from && (file->src[from - 1] == ' ' || file->src[from - 1] == '\t')) from--;
	if (from && file->src[from - 1] != '\n') return;
	while (to < file->src_len && (file->src[to] == ' ' || file->src[to] == '\t' || file->src[to] == '\r')) to++;
	if (to < file->src_len && file->src[to] == '\n') to++;
	else if (to < file->src_len && (file->src[to] != '/' || file->src[to + 1] != '/')) return;
	lint_fix_add(path, from, to, xstrdup(""), NONE, NONE);
}

/* ---- one value compared with constants: if chains and runs of guards ---- */
enum { LK_NUM = 1, LK_STR, LK_VARIANT };

/* a name with no lowercase letter and two capitals: a constant, MAX or KEY_F1 */
static int lint_caps(StrId name) {
	int caps = 0;
	for (const char *s = str_of(name); *s; s++) { if (*s >= 'a' && *s <= 'z') return 0; caps += *s >= 'A' && *s <= 'Z'; }
	return caps >= 2;
}
static int lint_const_kind(u32 k) {
	switch (NK(k)) {
	case N_INT: case N_CHAR: case N_FLOAT: return LK_NUM;
	case N_STR: return LK_STR;
	case N_TYPEREF: return LK_VARIANT;
	case N_UN: return NX(k) == T_MINUS && NK(NA(k)) == N_INT ? LK_NUM : 0;
	case N_IDENT: return lint_caps(NA(k)) ? LK_NUM : 0;
	case N_QUAL: return lint_caps(NB(k)) ? LK_NUM : 0;
	}
	return 0;
}
/* the same place written twice: x, a.b, a.b(), xs[2] */
static int lint_same(u32 a, u32 b) {
	if (NK(a) != NK(b)) return 0;
	switch (NK(a)) {
	case N_IDENT: return NA(a) == NA(b);
	case N_QUAL: return NA(a) == NA(b) && NB(a) == NB(b);
	case N_INT: return nums.v[NA(a)] == nums.v[NA(b)];
	case N_FIELDX: return TOKSTR(NT(a)) == TOKSTR(NT(b)) && lint_same(NA(a), NA(b));
	case N_DEREF: return lint_same(NA(a), NA(b));
	case N_INDEX: return lint_same(NA(a), NA(b)) && lint_same(NB(a), NB(b));
	case N_DOTCALL: return !extra.v[NB(a)] && !extra.v[NB(b)] && TOKSTR(NT(a)) == TOKSTR(NT(b)) && lint_same(NA(a), NA(b));
	}
	return 0;
}
/* the x of a condition x == K, x.equal("k") or x == K or x == L, and its first K; NONE for any other
   condition. Read before the condition is checked: checking turns some dot-calls into other nodes */
static u32 lint_subject(u32 c, int *kind, u32 *k) {
	if (NK(c) == N_BIN && NX(c) == T_EQEQ && (*kind = lint_const_kind(NB(c)))) { *k = NB(c); return NA(c); }
	if (NK(c) == N_BIN && NX(c) == T_OR) {
		u32 x = lint_subject(NA(c), kind, k), k2;
		int kind2;
		u32 y = x == NONE ? NONE : lint_subject(NB(c), &kind2, &k2);
		return y != NONE && lint_same(x, y) ? x : NONE;
	}
	static StrId s_equal;
	if (!s_equal) s_equal = intern_c("equal");
	if (NK(c) == N_DOTCALL && TOKSTR(NT(c)) == s_equal && extra.v[NB(c)] == 1 && NK(extra.v[NB(c) + 1]) == N_STR) {
		*kind = LK_STR; *k = extra.v[NB(c) + 1];
		return NA(c);
	}
	return NONE;
}
/* enum: the written variant, Kind.Mesh, or the written type of an if as, whose enum part is named in the hint */
static COLD void lint_chain_say(u32 tok, u32 subj, int kind, u32 count, u32 written) {
	const char *x = node_str(subj, 0, "x");
	/* a chain that starts at an else if: the switch goes inside that else */
	char mid[160] = "";
	if (toks.v[tok - 1].kind == T_ELSE) snprintf(mid, sizeof mid, "; it starts at this else if, so the switch goes in its else: } else { if %s %s { ... } }",
		x, kind == LK_VARIANT ? "as" : "==");
	if (kind == LK_STR)
		warn_at(tok, "%s is compared with %u strings in a row: a closed set of words is an enum, parsed once where the text "
			"comes in; else write if %s == { \"a\" => ... \"b\", \"c\" => ... else => ... }, where the else arm is required, and "
			"let v = if %s == { ... } gives a value%s", x, count, x, x, mid);
	else if (kind == LK_VARIANT) {
		const char *w = node_str(written, 0, "E.V"), *dot = strrchr(w, '.');
		warn_at(tok, "%s is compared with %u variants in a row: write if %s as %.*s.{ ... }, which lists every variant, so a new one "
			"is a compile error and not a fall-through%s", x, count, x, dot ? (int)(dot - w) : (int)strlen(w), w, mid);
	} else
		warn_at(tok, "%s is compared with %u constants in a row: write if %s == { A => ... B, C => ... else => ... }, where the else arm is "
			"required, and let v = if %s == { ... } gives a value; make a closed set of constants an enum%s", x, count, x, x, mid);
}
/* the constants a condition x == A or x == B or x.equal("a") compares with, by their source text */
static COLD void lint_consts_of(u32 c, StrId *out, u32 *cnt) {
	if (NK(c) == N_BIN && NX(c) == T_OR) { lint_consts_of(NA(c), out, cnt); lint_consts_of(NB(c), out, cnt); return; }
	u32 k = NK(c) == N_BIN ? NB(c) : NK(c) == N_DOTCALL ? extra.v[NB(c) + 1] : NONE;
	if (k != NONE && *cnt < 64) out[(*cnt)++] = node_text(k, 0);
}
/* two ifs of a run that test one constant both run: a switch would reject the second */
static COLD int lint_run_repeats(u32 first, u32 i, u32 j) {
	StrId seen[64];
	u32 cnt = 0;
	for (u32 r = i; r < j; r++) lint_consts_of(NA(extra.v[first + r]), seen, &cnt);
	for (u32 a = 0; a < cnt; a++)
		for (u32 b = a + 1; b < cnt; b++) if (seen[a] == seen[b]) return 1;
	return 0;
}
/* if x == A { } else if x == B { } else if x == C { }; an if x == { } the parser lowered has no if token past its head */
static void lint_if_chain(u32 n) {
	int kind, k2;
	u32 konst, k, s;
	u32 subj = lint_subject(NA(n), &kind, &konst);
	if (subj == NONE || lint_off(NT(n))) return;
	u32 count = 1;
	for (u32 x = n;; count++) {
		u32 els = extra.v[NB(x) + 1];
		if (els == NONE || NK(els) != N_IF || toks.v[NT(els)].kind != T_IF || (s = lint_subject(NA(els), &k2, &k)) == NONE || !lint_same(subj, s)) break;
		x = els;
	}
	if (count < 3 || !lint_first(NT(n))) return;
	u32 x = n;
	for (u32 i = 1; i < count; i++) { x = extra.v[NB(x) + 1]; lint_first(NT(x)); }   /* the rest of the chain is said with it */
	lint_chain_say(NT(n), subj, kind, count, konst);
}
/* x == "a" or x == "b" or x == "c", and x != "a" and x != "b" and x != "c": the same set, said in one expression.
   Called for an and or an or before it is checked; a run is said once, at its first comparison */
static void lint_cmp_flatten(u32 c, int op, u32 *out, u32 *cnt) {
	if (NK(c) == N_BIN && NX(c) == op) { lint_cmp_flatten(NA(c), op, out, cnt); lint_cmp_flatten(NB(c), op, out, cnt); }
	else if (*cnt < 64) out[(*cnt)++] = c;
}
static u32 lint_cmp_subject(u32 c, int cmp, int *kind, u32 *k) {
	if (NK(c) != N_BIN || NX(c) != cmp || !(*kind = lint_const_kind(NB(c)))) return NONE;
	*k = NB(c);
	return NA(c);
}
static void lint_cmp_run(u32 n) {
	int op = NX(n), cmp = op == T_OR ? T_EQEQ : T_NE;
	/* an arm of if x == { A, B => ... } is lowered to x == A or x == B, on the token of a case, not of an or */
	if (toks.v[NT(n)].kind != op || lint_off(NT(n))) return;
	u32 parts[64], cnt = 0;
	lint_cmp_flatten(n, op, parts, &cnt);
	for (u32 i = 0; i + 2 < cnt;) {
		int kind, k2;
		u32 konst, k, s;
		u32 subj = lint_cmp_subject(parts[i], cmp, &kind, &konst);
		if (subj == NONE) { i++; continue; }
		u32 j = i + 1;
		while (j < cnt && (s = lint_cmp_subject(parts[j], cmp, &k2, &k)) != NONE && lint_same(subj, s)) j++;
		if (j - i >= 3 && lint_first(NT(parts[i]))) {
			for (u32 r = i + 1; r < j; r++) lint_first(NT(parts[r]));   /* the rest of the run is said with it */
			const char *x = node_str(subj, 0, "x");
			const char *how = op == T_OR ? "or" : "and";
			if (kind == LK_STR)
				warn_at(NT(parts[i]), "%s is compared with %u strings in one %s chain: a closed set of words is an enum, parsed once where the "
					"text comes in; else write if %s == { \"a\", \"b\" => ... else => ... }", x, j - i, how, x);
			else if (kind == LK_VARIANT)
				warn_at(NT(parts[i]), "%s is compared with %u variants in one %s chain: write if %s as E.{ ... }, which lists every variant, so a "
					"new one is a compile error", x, j - i, how, x);
			else
				warn_at(NT(parts[i]), "%s is compared with %u constants in one %s chain: write if %s == { A, B => ... else => ... }, and make a closed "
					"set of constants an enum", x, j - i, how, x);
		}
		i = j;
	}
}
/* if x as A { } else if x as B { } else if x as C { } */
static void lint_ifas_chain(u32 n) {
	if (lint_off(NT(n))) return;
	u32 count = 1;
	for (u32 x = n;; count++) {
		u32 els = extra.v[NB(x) + 2];
		if (els == NONE || NK(els) != N_IFAS || toks.v[NT(els)].kind != T_IF || extra.v[NB(els) + 3] != NONE || !lint_same(NA(n), NA(els))) break;
		x = els;
	}
	if (count < 3 || !lint_first(NT(n))) return;
	u32 x = n;
	for (u32 i = 1; i < count; i++) { x = extra.v[NB(x) + 2]; lint_first(NT(x)); }
	lint_chain_say(NT(n), NA(n), LK_VARIANT, count, extra.v[NB(n)]);
}
/* a run of guards in a block: if x == A then return a / if x == B then ... Called for statement i, an N_IF,
   before it is checked; a run is said at its first statement */
static void lint_guard_run(u32 blk, u32 i) {
	u32 first = NA(blk), cnt = NB(blk), s = extra.v[first + i], subj, konst, k, s2;
	int kind, k2;
	if (i + 2 >= cnt || extra.v[NB(s) + 1] != NONE || (subj = lint_subject(NA(s), &kind, &konst)) == NONE) return;
	if (i) {   /* inside a run that started above */
		u32 p = extra.v[first + i - 1];
		if (NK(p) == N_IF && extra.v[NB(p) + 1] == NONE && (s2 = lint_subject(NA(p), &k2, &k)) != NONE && lint_same(subj, s2)) return;
	}
	u32 j = i + 1;
	for (; j < cnt; j++) {
		u32 t = extra.v[first + j];
		if (NK(t) != N_IF || extra.v[NB(t) + 1] != NONE || (s2 = lint_subject(NA(t), &k2, &k)) == NONE || !lint_same(subj, s2)) break;
	}
	if (j - i >= 3 && lint_run_repeats(first, i, j)) return;
	if (j - i < 3 || lint_off(NT(s)) || !lint_first(NT(s))) return;
	/* the rest of the run is said with it: a checked name == "a" is another node, which the test above does not know */
	for (u32 r = i + 1; r < j; r++) lint_first(NT(extra.v[first + r]));
	lint_chain_say(NT(s), subj, kind, j - i, konst);
}

/* ---- calls ---- */

/* f(x, true, false): a bare bool says nothing where it is passed */
static void lint_bool_args(u32 n, u32 d, const u32 *args, u32 nargs) {
	u32 any = 0;
	for (u32 i = 0; i < nargs && !any; i++) any = NK(args[i]) == N_BOOL;
	if (!any) return;
	u32 node = decls.v[d].node;
	if (decls.v[d].kind != D_FN || NK(node) != N_FN || mods.v[decls.v[d].mod].quiet_lints || lint_off(NT(n))) return;
	u32 ps = extra.v[NA(node)], np = extra.v[NA(node) + 1];
	u32 recv = NK(n) == N_DOTCALL;
	if (np < recv + 2) return;
	for (u32 i = recv; i < nargs && i < np; i++) {
		u32 a = args[i];
		if (NK(a) == N_NAMED) break;
		/* A generic value can happen to be bool, as in json::field(w, "ready", true). */
		if (NK(a) != N_BOOL || toks.v[NT(NA(extra.v[ps + i]))].kind != T_BOOL_T || !lint_first(NT(a))) continue;
		const char *p = str_of(TOKSTR(NT(extra.v[ps + i])));
		/* positional arguments cannot follow a named one, so the fix names the ones after it too */
		char rest[256]; size_t len = 0;
		rest[0] = 0;
		for (u32 j = i + 1; j < nargs && j < np && len < sizeof rest - 64; j++) {
			u32 b = args[j];
			if (NK(b) == N_NAMED) break;
			if (NK(b) == N_BLOCKEXPR) continue;
			const char *text = arg_text(b);
			if (strlen(text) > 24) text = "...";
			buf_addf(rest, sizeof rest, &len, ", %s = %s", str_of(TOKSTR(NT(extra.v[ps + j]))), text);
		}
		warn_at(NT(a), "a bare %s says nothing where it is passed: write %s = %s%s%s, or make %s an enum", NX(a) ? "true" : "false",
			p, NX(a) ? "true" : "false", rest, len ? " (what follows a named argument is named too)" : "", p);
	}
}
/* push(&mut xs, ...) on a prelude container: the value acted on goes in front, mut xs.push(...) */
static int lint_plain_shape(u32 n, const u32 *args, u32 nargs) {
	if (!nargs || NK(n) != N_CALL) return 0;
	u32 a = args[0];
	if (!((NK(a) == N_ADDR && (NF(a) & F_MUT)) || (NK(a) == N_MARK && NX(a) == MARK_MUT))) return 0;
	return NK(NA(n)) == N_IDENT && for_node_cur == NONE && !(node_cfl[n] & C_DIRECT) && !lint_off(NT(NA(n)));
}
static COLD void lint_plain_say(u32 n, u32 a, u32 nargs) {
	if (!lint_first(NT(NA(n)))) return;
	const char *f = str_of(NA(NA(n))), *mark = NF(a) & F_UNSAFEFN ? "#unsafe " : "";   /* clear(#unsafe &mut g): #unsafe mut g.clear() */
	warn_at(NT(NA(n)), "%s acts on %s: write %smut %s.%s(%s), the value acted on first", f, arg_text(a), mark, arg_text(a), f, nargs > 1 ? "..." : "");
	if (lint_fix_mode) lint_fix_plain(n);
}
static void lint_plain_call(u32 n, u32 d, const u32 *args, u32 nargs) {
	u32 m = decls.v[d].mod, node = decls.v[d].node;
	if (!lint_plain_shape(n, args, nargs) || !is_prelude_mod(m) || m == prelude_core_mod) return;
	static StrId s_allocator;
	if (!s_allocator) s_allocator = intern_c("allocator");
	if (NK(node) == N_FN && extra.v[NA(node) + 1] && TOKSTR(NT(extra.v[extra.v[NA(node)]])) == s_allocator) return;
	lint_plain_say(n, args[0], nargs);
}
/* a side of the == that equal(a, b) becomes, in parentheses when it is an operation: (x orelse "") == y */
static COLD const char *eq_side(u32 n, char *buf, size_t size) {
	const char *text = arg_text(n);
	if (NK(n) != N_BIN && NK(n) != N_UN && NK(n) != N_ORELSE && NK(n) != N_IS) return text;
	snprintf(buf, size, "(%s)", text);
	return buf;
}
static COLD void lint_equal_say(u32 n, const u32 *args) {
	char left[256], right[256];
	warn_at(NT(n), "Str compares with ==: write %s == %s", eq_side(args[0], left, sizeof left), eq_side(args[1], right, sizeof right));
	if (lint_fix_mode) lint_fix_equal(n, args);
}
/* a builtin the checker picked by name, after checking it: push(&mut xs, ...), equal(a, b) */
static void lint_builtin_call(u32 n, int b, const u32 *args, u32 nargs) {
	switch (b) {
	case BI_EQUAL:
		if (nargs == 2 && !lint_off(NT(n)) && lint_first(NT(n))) lint_equal_say(n, args);
		return;
	case BI_PUSH: case BI_POP: case BI_CLEAR: case BI_SWAP_REMOVE: case BI_RESIZE: case BI_INSERT_AT: case BI_REMOVE_AT:
	case BI_PUT: case BI_FETCH_PUT: case BI_REMOVE: case BI_GET_PTR: case BI_PUSH_STR: case BI_SORT: case BI_SORT_BY: case BI_ENSURE_CAP:
	case BI_TRY_PUSH: case BI_TRY_PUSH_STR: case BI_TRY_INSERT_AT: case BI_TRY_RESIZE: case BI_TRY_PUT:
		if (lint_plain_shape(n, args, nargs)) lint_plain_say(n, args[0], nargs);
	}
}
/* mem::is_null(p), mem::null[T](), mem::no_addr(): a pointer that may be absent is a ?*T, tested and made like any optional */
static void lint_null_call(u32 n, u32 d, const u32 *args, u32 nargs) {
	static StrId s_null, s_is_null, s_no_addr;
	if (!s_null) { s_null = intern_c("null"); s_is_null = intern_c("is_null"); s_no_addr = intern_c("no_addr"); }
	StrId name = decls.v[d].name;
	if ((name != s_null && name != s_is_null && name != s_no_addr) || decls.v[d].mod != prelude_mem_mod || prelude_mem_mod == NONE) return;
	if (lint_off(NT(n)) || !lint_first(NT(n))) return;
	if (name != s_is_null) warn_at(NT(n), "a pointer that may be absent is a ?*T, and its absence is none: write none");
	else if (nargs == 1) {
		const char *p = arg_text(args[0]);
		warn_at(NT(n), "a *T is never null: declare %s a ?*T (an extern's result too) and write %s == none, or if let", p, p);
	}
}
static void lint_call(u32 n, u32 d, const u32 *args, u32 nargs) {
	lint_null_call(n, d, args, nargs);
	if (decls.v[d].aux2 == BI_EQUAL && (decls.v[d].flags & DF_BUILTIN) && nargs == 2 && !lint_off(NT(n)) && lint_first(NT(n))) {
		lint_equal_say(n, args);
		return;
	}
	lint_plain_call(n, d, args, nargs);
	if (!(decls.v[d].flags & DF_BUILTIN)) lint_bool_args(n, d, args, nargs);
}

/* ---- conversions that say nothing ---- */

/* s.as_str() == "x" on a String: a String compares with a Str as it is. x: a checked operand; other: the other one */
static void lint_eq_as_str(u32 x, u32 other) {
	static StrId s_as_str;
	if (!s_as_str) s_as_str = intern_c("as_str");
	if (NK(x) != N_DOTCALL || TOKSTR(NT(x)) != s_as_str || extra.v[NB(x)] != 0) return;
	TypeId t = node_type[NA(x)];
	if (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
	if (t != TYPE_STRING || lint_off(NT(x)) || !lint_first(NT(x))) return;
	warn_at(NT(x), "a String compares with a Str as it is: drop the .as_str() of %s", arg_text(NA(x)));
	if (lint_fix_mode) lint_fix_as_str(x, other);
}
/* #cast(f64, n) where n widens by itself; #cast(f32, n) of an integer, which f32(n) converts the same, unchecked;
   #cast(*u8, 0) for a null, which is the none of a ?*u8 */
static void lint_cast(u32 n, TypeId from, TypeId to) {
	if (lint_off(NT(n))) return;
	if (type_is_num(from) && type_is_num(to) && from != to && widen_ok(from, to) && lint_first(NT(n)))
		warn_at(NT(n), "%s widens to %s without loss: write %s(%s); #cast is for keeping the low bits on purpose", type_str(from), type_str(to),
			type_str(to), arg_text(NB(n)));
	else if (type_is_int(from) && type_is_float(to) && lint_first(NT(n)))
		warn_at(NT(n), "%s to %s is the same conversion either way, with no check: write %s(%s); #cast is for keeping the low bits on purpose",
			type_str(from), type_str(to), type_str(to), arg_text(NB(n)));
	else if (TK(to) == TY_PTR && NK(NB(n)) == N_INT && nums.v[NA(NB(n))] == 0 && lint_first(NT(n)))
		warn_at(NT(n), "a %s is never null: a pointer that may be absent is a ?%s, and its absence is none", type_str(to), type_str(to));
}
/* [N]T[a, b, c] written as a list: the [a, b, c] part of its source, or NULL for [N]T(fill = x) or broken code */
static COLD const char *bare_list_text(u32 lit) {
	if (NK(lit) != N_FIXEDLIT || extra.v[NB(lit)] == 0) return NULL;
	u32 lo, hi;
	if (!node_tokens(lit, &lo, &hi) || toks.v[hi].kind != T_RBRACK) return NULL;
	u32 open = hi;
	for (int depth = 0; open > lo; open--) {   /* back from the list's ] to its [ */
		if (toks.v[open].kind == T_RBRACK) depth++;
		else if (toks.v[open].kind == T_LBRACK && --depth == 0) break;
	}
	const char *whole = node_str(lit, 0, NULL);
	u32 skip = toks.v[open].off - toks.v[lo].off;
	return whole && open > lo && skip < strlen(whole) ? whole + skip : NULL;
}
/* [N]T[a, b, c] where a []T or a [N]T of its elements is wanted: the bare list takes its type from there.
   Not for the arguments of a generic's instance: there the [N]T is what T was inferred from */
static int lint_lists_off;
static void lint_fixed_list(u32 n, TypeId exp) {
	if (exp == NONE || lint_lists_off || NK(n) != N_FIXEDLIT || extra.v[NB(n)] == 0 || lint_off(NT(n))) return;
	TypeId t = node_type[n];
	if (TK(exp) == TY_PTR) exp = types.v[exp].a;
	while (TK(exp) == TY_OPT || TK(exp) == TY_RESULT) exp = types.v[exp].a;
	if (t == NONE || TK(t) != TY_FIXED || (TK(exp) != TY_SLICE && TK(exp) != TY_FIXED) || types.v[exp].a != types.v[t].a) return;
	if (TK(exp) == TY_FIXED && types.v[exp].b != types.v[t].b) return;   /* the lengths differ: that is an error, not a style */
	if (TK(exp) == TY_SLICE && types.v[exp].b) return;   /* a []mut T takes no list */
	const char *list = bare_list_text(n);
	if (!list || !lint_first(NT(n))) return;
	char want[256];
	if (TK(exp) == TY_SLICE) snprintf(want, sizeof want, "[]%s", type_str(types.v[exp].a));
	else snprintf(want, sizeof want, "%s", type_str(exp));
	if (strlen(list) > 60) warn_at(NT(n), "a %s is wanted here, so the list takes its type: drop the %s before it", want, type_str(t));
	else warn_at(NT(n), "a %s is wanted here, so the list takes its type: drop the %s, write %s", want, type_str(t), list);
}
static void lint_while_true(u32 n) {
	if (NK(NA(n)) != N_BOOL || !NX(NA(n)) || lint_off(NT(n)) || !lint_first(NT(n))) return;
	u32 t = NT(n);
	warn_at(t, "while true is loop { }");
	if (lint_fix_mode && !errors_quiet && toks.v[t].kind == T_WHILE && toks.v[t + 1].kind == T_TRUE && toks.v[t + 2].kind == T_LBRACE && lint_one_line(t, t + 1))
		lint_fix_add(t, toks.v[t].off, lint_tok_end(t + 1), xstrdup("loop"), NONE, NONE);
}

/* ---- orelse { one thing } on one line ---- */

static u32 lint_returned = NONE;   /* the value of the return being checked: return a orelse return b says return twice */

/* x orelse { panic("..") }, { continue }, { return v }: orelse takes one exit or one operand bare, so the braces add
   nothing. Only a block written on one line: over several lines the braces are what keeps a long statement readable. */
static void lint_orelse_braces(u32 n, u32 block, int is_opt) {
	u32 open = NT(block);
	if (NK(block) != N_BLOCK || NB(block) != 1 || lint_off(open) || toks.v[open].kind != T_LBRACE) return;
	u32 only = extra.v[NA(block)];
	switch (NK(only)) {
	case N_BREAK: case N_CONTINUE: break;
	/* only on an optional in Nothing do the braces add nothing: elsewhere a bare orelse return hands up or is refused */
	case N_RETURN: if (NA(only) == NONE ? fret != TYPE_NOTHING || !is_opt : n == lint_returned) return; break;
	case N_EXPRSTMT: {
		/* an operator would need parentheses after orelse, and an if or a match reads on past it */
		u32 k = NK(NA(only));
		if (k == N_BIN || k == N_IS || k == N_ORELSE || k == N_IF || k == N_IFLET || k == N_IFAS || k == N_MATCH || k == N_BLOCK || k == N_BLOCKEXPR) return;
		/* orelse name { is the error binding */
		if (toks.v[open + 1].kind == T_IDENT && toks.v[open + 2].kind == T_LBRACE) return;
		break;
	}
	default: return;
	}
	u32 close = open + 1;
	for (int depth = 1; close < toks.n; close++) {
		if (toks.v[close].kind == T_LBRACE) depth++;
		else if (toks.v[close].kind == T_RBRACE && --depth == 0) break;
	}
	if (close >= toks.n || close == open + 1) return;
	const char *src = mods.v[toks.v[open].mod].src;
	u32 from = toks.v[open + 1].off, to = toks.v[close].off;
	if (memchr(src + toks.v[open].off, '\n', to - toks.v[open].off)) return;
	while (to > from && src[to - 1] == ' ') to--;
	if (!lint_first(open)) return;
	warn_at(open, "the braces after orelse add nothing: write orelse %.*s", (int)(to - from), src + from);
	if (lint_fix_mode) lint_fix_orelse(open, close, from, to);
}

/* ---- imports ---- */

/* name:: among the tokens first..end */
static int lint_names_module(u32 first, u32 end, StrId name) {
	for (u32 t = first; t + 1 < end; t++) if (toks.v[t].kind == T_IDENT && toks.v[t + 1].kind == T_COLONCOLON && TOKSTR(t) == name) return 1;
	return 0;
}
/* a parameter of fn named like an import, where the body names the module too: path::join(path, name). A parameter
   named for its type's module, context: *mut context::Context, reads well and is left alone */
static COLD void lint_param_import(u32 fn, u32 param) {
	u32 tok = NT(param), body = extra.v[NA(fn) + 3], end = tok + 1, file_end = mods.v[toks.v[tok].mod].tok_end;
	StrId name = TOKSTR(tok);
	if (body == NONE || NT(body) < tok || toks.v[NT(body)].kind != T_LBRACE) return;
	u32 lo = NT(body), hi = lo + 1;
	for (int depth = 1; hi < file_end && depth; hi++) depth += toks.v[hi].kind == T_LBRACE ? 1 : toks.v[hi].kind == T_RBRACE ? -1 : 0;
	for (int depth = 0; end < lo; end++) {   /* the parameter ends at its comma or at the ) of the list */
		int k = toks.v[end].kind;
		if (k == T_LPAREN || k == T_LBRACK) depth++;
		else if ((k == T_RPAREN || k == T_RBRACK) && depth-- == 0) break;
		else if (k == T_COMMA && !depth) break;
	}
	if (lint_names_module(tok + 1, end, name) || !lint_names_module(lo, hi, name)) return;
	warn_at(tok, "the parameter %s is named like the import %s, and %s names both: a bare %s is the parameter, %s:: the module; rename the parameter",
		str_of(name), str_of(name), str_of(TOKSTR(NT(fn))), str_of(name), str_of(name));
}
/* a module with a #library, #framework, #c_source or #js_source: importing it links something, named or not.
   Not a std module: its OS file's library serves only its own functions (std/rand links bcrypt on windows) */
enum { LINT_IMPORT_TOKENS = 1, LINT_LINKS_CHECKED = 2, LINT_LINKS = 4 };
static int lint_unit_links(u32 unit) {
	for (u32 fi = unit; fi < mods.n && mods.v[fi].unit == unit; fi++) {
		if (mods.v[fi].is_std) return 0;
		u32 root = mods.v[fi].root;
		for (u32 i = 0; i < NB(root); i++) if (NK(extra.v[NA(root) + i]) == N_LIBRARY) return 1;
	}
	return 0;
}
static int lint_links(u32 unit, u8 *state) {
	if (!(state[unit] & LINT_LINKS_CHECKED)) {
		state[unit] |= LINT_LINKS_CHECKED;
		if (lint_unit_links(unit)) state[unit] |= LINT_LINKS;
	}
	return state[unit] & LINT_LINKS;
}
static void lint_import_named(u32 unit, StrId name) {
	u32 d = module_lookup(unit, name);
	if (d != NONE && decls.v[d].kind == D_IMPORT) decls.v[d].aux2 |= IMPORT_NAMED;
}
/* name:: and use name among the tokens of a module's files: what checking did not resolve, in a generic nobody
   instantiates or a test body */
static COLD void lint_imports_in_tokens(u32 unit) {
	static StrId s_use;
	if (!s_use) s_use = intern_c("use");
	for (u32 fi = unit; fi < mods.n && mods.v[fi].unit == unit; fi++) {
		Module *file = &mods.v[fi];
		StrId seen[64];   /* the names looked up last: a file names few modules, many times */
		memset(seen, 0xff, sizeof seen);
		for (u32 t = file->tok_first; t + 1 < file->tok_end; t++) {
			if (toks.v[t].kind != T_IDENT) continue;
			StrId name = TOKSTR(t);
			if (toks.v[t + 1].kind == T_COLONCOLON) {
				if (seen[name & 63] == name) continue;
				seen[name & 63] = name;
				lint_import_named(unit, name);
			} else if (toks.v[t + 1].kind == T_IDENT && name == s_use) {   /* use a, b */
				for (u32 u = t + 1; u < file->tok_end && toks.v[u].kind == T_IDENT; u += 2) {
					lint_import_named(unit, TOKSTR(u));
					if (u + 1 >= file->tok_end || toks.v[u + 1].kind != T_COMMA) break;
				}
			}
		}
	}
}
static int lint_word_byte(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
/* name:: or use ... name in source text: a _test file this load left out, read as text */
static COLD int lint_text_names(const char *src, const char *name) {
	size_t nl = strlen(name);
	for (const char *p = src; (p = strstr(p, name)); p += nl) {
		int start = p == src || !(lint_word_byte(p[-1]));
		if (!start) continue;
		if (p[nl] == ':' && p[nl + 1] == ':') return 1;
		/* use a, name */
		const char *line = p;
		while (line > src && line[-1] != '\n') line--;
		while (*line == ' ' || *line == '\t') line++;
		if (!strncmp(line, "use ", 4) && !lint_word_byte(p[nl])) return 1;
	}
	return 0;
}
/* name as a whole word in source text */
static COLD int lint_text_word(const char *src, const char *name) {
	size_t nl = strlen(name);
	for (const char *p = src; (p = strstr(p, name)); p += nl)
		if ((p == src || !lint_word_byte(p[-1])) && !lint_word_byte(p[nl])) return 1;
	return 0;
}
/* a file's name, past its folders */
static const char *lint_base_name(const char *path) {
	for (const char *c = path; *c; c++) if (*c == '/' || *c == '\\') path = c + 1;
	return path;
}
enum { LINT_TEST_FILES, LINT_OS_FILES, LINT_OTHER_FILES };   /* what lint_test_names reads: _test files, another OS's, both */
/* Read each omitted file once for the unit's pending warnings. A _test file shares its module's imports;
   private declarations may also be used in another OS's file. The editor's buffer takes precedence over disk.
   Clear the names these files mention; NONE means there is no warning to check at that slot. */
static COLD void lint_test_names(u32 unit, StrId *pending, u32 count,
	int (*names)(const char *src, const char *name), int which) {
	u32 remaining = 0;
	for (u32 i = 0; i < count; i++) remaining += pending[i] != NONE;
	if (!remaining) return;
	if (which == LINT_TEST_FILES) for (u32 fi = unit; fi < mods.n && mods.v[fi].unit == unit; fi++) if (mods.v[fi].is_test) return;
	const char *key = mods.v[unit].key;
	if (!key) return;
	const char *slash = strrchr(key, '/'), *base = slash ? slash + 1 : key;
	char dir[4096], own[512];
	snprintf(own, sizeof own, "%s.pmr", base);
	/* a folder module: key is the folder, which holds base.pmr; any _test file in it is the module's */
	int folder = 0;
	DIR *d = opendir(key);
	if (d) {
		for (struct dirent *e; (e = readdir(d));) folder |= !strcmp(e->d_name, own);
		closedir(d);
	}
	if (folder) snprintf(dir, sizeof dir, "%s", key);
	else snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - key) : 1, slash ? key : ".");
	if (!(d = opendir(dir))) return;
	size_t bl = strlen(base);
	for (struct dirent *e; remaining && (e = readdir(d));) {
		size_t l = strlen(e->d_name);
		if (which != LINT_TEST_FILES) {
			/* x_windows.pmr, or any OS's file in a folder module, that this load did not read */
			size_t base_len;
			if (l < 4 || strcmp(e->d_name + l - 4, ".pmr")) continue;
			int test = l >= 9 && !strcmp(e->d_name + l - 9, "_test.pmr");
			if (test && which == LINT_OS_FILES) continue;
			if (!os_suffix(e->d_name, test ? l - 9 : l - 4, &base_len) || (!folder && (base_len != bl || memcmp(e->d_name, base, bl)))) continue;
			int loaded = 0;
			for (u32 fi = unit; fi < mods.n && mods.v[fi].unit == unit && !loaded; fi++)
				loaded = !strcmp(lint_base_name(mods.v[fi].path), e->d_name);
			if (loaded) continue;
		} else if (l < 9 || strcmp(e->d_name + l - 9, "_test.pmr")) continue;
		else if (!folder) {
			/* x_test.pmr, x_unix_test.pmr, x_linux_test.pmr and the other OSes' */
			if (l < bl + 9 || memcmp(e->d_name, base, bl)) continue;
			const char *mid = e->d_name + bl;
			size_t ml = l - bl - 9;
			int ours = ml == 0 || (ml == 5 && !memcmp(mid, "_unix", 5)) || (ml == 6 && !memcmp(mid, "_linux", 6)) ||
				(ml == 6 && !memcmp(mid, "_macos", 6)) || (ml == 8 && !memcmp(mid, "_windows", 8)) || (ml == 5 && !memcmp(mid, "_wasm", 5));
			if (!ours) continue;
		}
		char path[8192];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		u32 len;
		char *src = read_file(path, &len);
		if (!src) continue;
		for (u32 i = 0; i < count; i++) if (pending[i] != NONE && names(src, str_of(pending[i]))) {
			pending[i] = NONE;
			remaining--;
		}
		free(src);
	}
	closedir(d);
}
static int lint_prelude_import(const Decl *dd) {
	return (dd->aux == prelude_mem_mod || dd->aux == prelude_op_mod) && NB(dd->node) == NONE;
}
static int lint_file_has_os(u32 tok) {
	const char *base = lint_base_name(mods.v[toks.v[tok].mod].path);
	size_t l = strlen(base);
	size_t stem = l >= 9 && !strcmp(base + l - 9, "_test.pmr") ? l - 9 : l >= 4 && !strcmp(base + l - 4, ".pmr") ? l - 4 : 0;
	size_t bl;
	return stem && os_suffix(base, stem, &bl) != NULL;
}
/* The lint passes' scratch. vgrow stores the new block only once the allocation returned, so a jump out of a full
   memory leaves each vector whole; the next pass reuses it, and a pass that finishes frees it */
static VEC(u8) lint_unit_state;
static VecU32 lint_pending;
static StrId *lint_pending_take(u32 count) {
	lint_pending.n = 0;
	vgrow(lint_pending, count);
	lint_pending.n = count;
	return lint_pending.v;
}
static void lint_scratch_free(void) {
	free(lint_unit_state.v); memset(&lint_unit_state, 0, sizeof lint_unit_state);
	free(lint_pending.v); memset(&lint_pending, 0, sizeof lint_pending);
}
/* a lazily parsed std module skips bodies, so an import they name has no token: look in its source text */
static void lint_import_in_std_text(Decl *dd) {
	if (dd->aux2 || !parse_lazy_std) return;
	for (u32 fi = dd->mod; fi < mods.n && mods.v[fi].unit == dd->mod; fi++) {
		Module *file = &mods.v[fi];
		if (file->is_std && lint_text_names(file->src, str_of(dd->name))) {
			dd->aux2 |= IMPORT_NAMED;
			return;
		}
	}
}
/* An import nothing names (qual_module marks the ones it resolves), and a parameter named like an import */
static COLD void lint_imports(void) {
	lint_unit_state.n = 0;
	vgrow(lint_unit_state, mods.n + 1);
	u8 *state = lint_unit_state.v;
	memset(state, 0, mods.n + 1);
	u32 test_unit = NONE, first = 0;
	StrId *pending = NULL;
	u8 import_names[256] = {0};       /* the low byte of each import's name: most parameters are looked up no further */
	for (u32 d = 0; d < decls.n; d++) if (decls.v[d].kind == D_IMPORT) import_names[decls.v[d].name & 255] = 1;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind == D_IMPORT && dd->node != NONE && lint_prelude_import(dd)) {
			if (lint_off(dd->tok)) continue;
			warn_at(dd->tok, "std/%s is in every program: %s:: works with no import, remove it", str_of(mods.v[dd->aux].std_name), str_of(mods.v[dd->aux].std_name));
			if (lint_fix_mode) lint_fix_import(dd->tok);
		} else if (dd->kind == D_IMPORT && dd->node != NONE && !dd->aux2 && !lint_off(dd->tok) && !lint_links(dd->aux, state)) {
			u32 unit = dd->mod;
			if (!(state[unit] & LINT_IMPORT_TOKENS)) {
				state[unit] |= LINT_IMPORT_TOKENS;
				lint_imports_in_tokens(unit);
			}
			lint_import_in_std_text(dd);
			if (!dd->aux2) {
				if (test_unit != unit) {
					/* collect_module emits the source imports with their unit's declarations, in file order. */
					u32 end = d + 1;
					while (end < decls.n && decls.v[end].mod == unit) end++;
					pending = lint_pending_take(end - d);
					first = d;
					test_unit = unit;
					for (u32 i = d; i < end; i++) {
						Decl *p = &decls.v[i];
						int unnamed = p->kind == D_IMPORT && p->node != NONE && !p->aux2 &&
							!lint_prelude_import(p) && !lint_off(p->tok) && !lint_links(p->aux, state);
						/* a later import found in the std text costs no read of the omitted files */
						if (unnamed && i > d) lint_import_in_std_text(p);
						pending[i - d] = unnamed && !p->aux2 ? p->name : NONE;
					}
					lint_test_names(unit, pending, end - d, lint_text_names, LINT_TEST_FILES);
					/* another OS's file of the module shares the imports of its common files, not of an OS-specific file */
					int any_common = 0;
					for (u32 i = d; i < end; i++) any_common |= pending[i - d] != NONE && !lint_file_has_os(decls.v[i].tok);
					if (any_common) {
						u32 n = end - d;
						StrId *saved = xcalloc(sizeof(StrId) * n);
						for (u32 i = 0; i < n; i++) {
							if (pending[i] != NONE && lint_file_has_os(decls.v[d + i].tok)) { saved[i] = pending[i]; pending[i] = NONE; }
							else saved[i] = NONE;
						}
						lint_test_names(unit, pending, n, lint_text_names, LINT_OTHER_FILES);
						for (u32 i = 0; i < n; i++) if (saved[i] != NONE) pending[i] = saved[i];
						free(saved);
					}
				}
				if (pending[d - first] != NONE) {
					warn_at(dd->tok, "%s is imported and never named: remove the import", str_of(dd->name));
					if (lint_fix_mode) lint_fix_import(dd->tok);
				}
			}
		}
		if (dd->kind != D_FN || (dd->flags & DF_INSTANCE) || dd->node == NONE || NK(dd->node) != N_FN || lint_off(dd->tok)) continue;
		u32 params = extra.v[NA(dd->node)], count = extra.v[NA(dd->node) + 1];
		for (u32 i = 0; i < count; i++) {
			StrId name = TOKSTR(NT(extra.v[params + i]));
			u32 m = import_names[name & 255] ? module_lookup(dd->mod, name) : NONE;
			if (m != NONE && decls.v[m].kind == D_IMPORT) lint_param_import(dd->node, extra.v[params + i]);
		}
	}
	lint_scratch_free();
}

/* A private declaration nothing names: a function, an extern, a global, a type or an error. What checking named is
   in use; the rest is read from the tokens, since a generic nobody instantiates is not checked and a call in it still
   names the function. Any token of the name counts, a field or a local of the same name too, so the lint misses some
   but never warns about a declaration in use */
static int lint_decl_unused_candidate(Decl *dd) {
	if ((dd->flags & (DF_PUB | DF_INSTANCE | DF_BUILTIN | DF_PRIVOP)) || dd->hook != NONE) return 0;
	if (dd->node == NONE || lint_off(dd->tok)) return 0;
	Module *file = &mods.v[toks.v[dd->tok].mod];
	if (file->is_std) return 0;
	u32 n = dd->node;
	switch (dd->kind) {
	case D_FN: {
		if (NK(n) != N_FN || NX(n) != FN_ORDINARY || (NF(n) & F_EXPORTFN)) return 0;
		StrId name = TOKSTR(NT(n));
		if (name == S_main) return 0;
		return !file->is_test || strncmp(str_of(name), "test_", 5);   /* pomar test runs test_ functions */
	}
	case D_EXTERN: return NK(n) == N_EXTERN;
	case D_STATIC: return NK(n) == N_STATIC && dd->name != S_blank;
	case D_TYPE:
		if (NK(n) == N_STRUCT) return !NX(n);   /* a #builtin struct is the compiler's */
		return NK(n) == N_ENUM || NK(n) == N_ERROR || NK(n) == N_ERRSET;
	}
	return 0;
}
static int lint_by_unit(const void *a, const void *b) {
	u32 x = *(const u32 *)a, y = *(const u32 *)b;
	if (decls.v[x].mod != decls.v[y].mod) return decls.v[x].mod < decls.v[y].mod ? -1 : 1;
	return x < y ? -1 : x > y;
}
static COLD void lint_unused_decls(void) {
	VecU32 cands = {0};
	/* what checked code named is in use: no token scan for it */
	for (u32 d = 0; d < decls.n; d++) if (!(d < fn_used_n && fn_used[d]) && lint_decl_unused_candidate(&decls.v[d])) vpush(cands, d);
	if (!cands.n) return;
	qsort(cands.v, cands.n, sizeof *cands.v, lint_by_unit);
	U32Map uses = {0};        /* per unit: a candidate's name, how many tokens name it outside its declarations */
	U32Map decl_toks = {0};   /* per unit: the name token of each candidate, which declares it and is no use */
	StrId top = 0;            /* the largest candidate name: want has a bit per name up to it */
	for (u32 c = 0; c < cands.n; c++) if (TOKSTR(NT(decls.v[cands.v[c]].node)) > top) top = TOKSTR(NT(decls.v[cands.v[c]].node));
	u8 *want = xcalloc(top / 8 + 1);   /* per unit: the candidates' names, so most tokens are passed over with no map lookup */
	for (u32 lo = 0, hi; lo < cands.n; lo = hi) {
		u32 unit = decls.v[cands.v[lo]].mod;
		u32map_clear(&uses);
		u32map_clear(&decl_toks);
		for (hi = lo; hi < cands.n && decls.v[cands.v[hi]].mod == unit; hi++) {
			u32 node = decls.v[cands.v[hi]].node;
			StrId name = TOKSTR(NT(node));
			u32map_put(&uses, name, 0);
			u32map_put(&decl_toks, NT(node), 1);
			want[name >> 3] |= (u8)(1u << (name & 7));
		}
		for (u32 fi = unit; fi < mods.n && mods.v[fi].unit == unit; fi++) {
			for (u32 t = mods.v[fi].tok_first; t < mods.v[fi].tok_end; t++) {
				StrId name = TOKSTR(t);
				if (name > top || !(want[name >> 3] & (1u << (name & 7)))) continue;
				if (toks.v[t].kind != T_IDENT && toks.v[t].kind != T_TIDENT) continue;
				u32 count = u32map_get(&uses, name);
				if (count == NONE || u32map_get(&decl_toks, t) != NONE) continue;
				u32map_put(&uses, name, count + 1);
			}
		}
		for (u32 c = lo; c < hi; c++) { StrId name = TOKSTR(NT(decls.v[cands.v[c]].node)); want[name >> 3] = 0; }
		StrId *pending = lint_pending_take(hi - lo);
		for (u32 c = lo; c < hi; c++) {
			StrId name = TOKSTR(NT(decls.v[cands.v[c]].node));
			pending[c - lo] = u32map_get(&uses, name) ? NONE : name;
		}
		lint_test_names(unit, pending, hi - lo, lint_text_word, LINT_TEST_FILES);
		lint_test_names(unit, pending, hi - lo, lint_text_word, LINT_OS_FILES);
		for (u32 c = lo; c < hi; c++) {
			u32 node = decls.v[cands.v[c]].node;
			StrId name = pending[c - lo];
			if (name == NONE || u32map_get(&uses, name)) continue;
			u32map_put(&uses, name, 1);   /* one warning per name: overloads share it */
			warn_at(NT(node), "%s is private and nothing names it: delete it", str_of(decl_node_name(node)));
		}
	}
	lint_scratch_free();
	free(uses.slots);
	free(decl_toks.slots);
	free(want);
	free(cands.v);
}

/* _ and _name: a binding or parameter left unused on purpose */
static int is_ignored_name(StrId name) { return name == S_blank || str_of(name)[0] == '_'; }

/* the places of the unused locals reported, pairs of module and offset: each instance of a lazily parsed std
   generic reads its body again, into tokens of its own */
static VecU32 local_lint_said;
static int lint_local_first(u32 tok) {
	if (!lint_first(tok)) return 0;
	for (u32 i = 0; i < local_lint_said.n; i += 2)
		if (local_lint_said.v[i] == toks.v[tok].mod && local_lint_said.v[i + 1] == toks.v[tok].off) return 0;
	vpush(local_lint_said, toks.v[tok].mod); vpush(local_lint_said, toks.v[tok].off);
	return 1;
}
static VecU32 param_unread_fns;   /* the functions checked with a parameter nothing read, for lint_unused_params */
/* A binding nothing read, when its scope ends. A parameter: its function is looked at once the program is checked.
   A local, let, for, if let, orelse err or a block's parameter: a warning now */
static NOINLINE void lint_unread(u32 decl) {
	Decl *d = &decls.v[decl];
	if (d->kind == D_PARAM) {
		if (cur_fn != NONE && (!param_unread_fns.n || param_unread_fns.v[param_unread_fns.n - 1] != cur_fn)) vpush(param_unread_fns, cur_fn);
		return;
	}
	if (d->kind != D_LOCAL || (d->flags & DF_SYNTH) || errors_quiet || err_peeking || n_errors > fn_errors_before) return;
	/* _, _name; #name is the parser's, the subject of a value switch */
	if (is_ignored_name(d->name) || str_of(d->name)[0] == '#' || d->tok == NONE || lint_off(d->tok)) return;
	if (TK(d->type) == TY_BAD || d->type == TYPE_NOTHING) return;
	if (d->aux != NONE && !(d->flags & DF_BORROW)) return;   /* an own value not consumed is an error already */
	if (is_result_type(d->type)) return;                       /* so is a T | E never handled */
	if (!lint_local_first(d->tok)) return;
	if (d->flags & DF_WRITTEN) warn_at(d->tok, "%s is written but never read: remove it, or name it _", str_of(d->name));
	else warn_at(d->tok, "%s is never used: remove it, or name it _", str_of(d->name));
}

/* a name_linux.pmr or the like: its functions keep the signature the other OSes' files give them */
static int lint_os_file(u32 tok) {
	const char *name = lint_base_name(mods.v[toks.v[tok].mod].path);
	size_t len = strlen(name), base;
	if (mods.v[toks.v[tok].mod].is_test) return 0;   /* a test file's helpers mirror no other OS's */
	if (len > 4 && !strcmp(name + len - 4, ".pmr")) len -= 4;
	return os_suffix(name, len, &base) != NULL;
}
/* A call in a generic instance's body whose argument has a type the instance put for a type parameter:
   sink.line_to(x, y) with S = Counter. The generic calls a function of that name on each type it is made for, so
   each keeps the shape the call gives it */
static COLD NOINLINE void lint_protocol_call(u32 d, const u32 *args, u32 nargs) {
	Inst *fi = &fn_insts.v[inst_ctx];
	for (u32 a = 0; a < nargs; a++) {
		u32 arg = args[a];
		while (NK(arg) == N_NAMED) arg = NA(arg);
		TypeId t = node_type[arg];
		while (t != NONE && TK(t) == TY_PTR) t = types.v[t].a;
		for (u32 k = 0; t != NONE && k < fi->n; k++) if (fi->args[k] == t) { decls.v[d].flags |= DF_FIXEDSIG; return; }
	}
}
/* The names in the bodies of the program's generics nothing instantiates. Such a body is not checked, so a function
   whose address it takes is not marked: one it names keeps its shape. std reaches the program's functions through
   hooks */
static COLD void lint_generic_names(U32Map *names) {
	U32Map made = {0};   /* the nodes of the generics something instantiates */
	for (u32 i = 0; i < fn_insts.n; i++) u32map_put(&made, decls.v[fn_insts.v[i].decl].node, 1);
	for (u32 fi = 0; fi < mods.n; fi++) {
		Module *file = &mods.v[fi];
		if (file->is_std || file->root == NONE) continue;
		for (u32 i = 0; i < NB(file->root); i++) {
			u32 n = extra.v[NA(file->root) + i], grec, gft;
			if (NK(n) != N_FN || !generic_params(n, &grec, &gft)) continue;
			u32 body = extra.v[NA(n) + 3];
			if (body == NONE || u32map_get(&made, n) != NONE) continue;
			u32 end = i + 1 < NB(file->root) ? NT(extra.v[NA(file->root) + i + 1]) : file->tok_end;
			for (u32 t = NT(body); t < end; t++) {
				if (toks.v[t].kind == T_IDENT) u32map_put(names, TOKSTR(t), 1);
				/* Type.name: the function on the type, as decl_node_name spells it */
				else if (toks.v[t].kind == T_TIDENT && t + 2 < end && toks.v[t + 1].kind == T_DOT && toks.v[t + 2].kind == T_IDENT)
					u32map_put(names, type_fn_name(TOKSTR(t), TOKSTR(t + 2)), 1);
			}
		}
	}
	free(made.slots);
}
/* another instance of the generic `of` comes from reads its parameter i */
static int lint_other_instance_reads(Inst *of, u32 i) {
	for (u32 k = 0; k < fn_insts.n; k++) {
		Inst *fi = &fn_insts.v[k];
		if (fi->decl != of->decl || fi->result == NONE || fi->result >= decls.n || decls.v[fi->result].kind != D_FN) continue;
		Sig *s = &sigs.v[decls.v[fi->result].aux];
		if (i < s->np && sparams.v[s->pstart + i].decl != NONE && (decls.v[sparams.v[s->pstart + i].decl].flags & DF_READ)) return 1;
	}
	return 0;
}
/* A parameter of a checked function nothing reads, in the functions lint_unread kept. Once every body and instance
   is checked: a function whose address is taken anywhere keeps its shape, and a generic's parameter is unused only
   when no instance reads it */
static COLD void lint_unused_params(void) {
	if (n_errors || errors_quiet || !param_unread_fns.n) return;
	U32Map generic_names = {0};   /* lint_generic_names, made at the first warning */
	int generic_names_made = 0;
	for (u32 c = 0; c < param_unread_fns.n; c++) {
		u32 d = param_unread_fns.v[c];
		Decl *dd = &decls.v[d];
		if (dd->kind != D_FN || dd->node == NONE || NK(dd->node) != N_FN || NX(dd->node) != FN_ORDINARY) continue;
		if (dd->hook != NONE || (NF(dd->node) & F_EXPORTFN) || (dd->flags & (DF_BUILTIN | DF_GENERIC | DF_FIXEDSIG))) continue;
		Inst *fi = (dd->flags & DF_INSTANCE) ? fn_inst_of(d) : NULL;
		if ((dd->flags & DF_INSTANCE) && (!fi || (decls.v[fi->decl].flags & DF_FIXEDSIG))) continue;   /* no fi: a generated JSON conversion */
		if (lint_off(dd->tok)) continue;
		Sig *s = &sigs.v[dd->aux];
		int quiet = -1;   /* worked out at its first unused parameter: an unchecked generic may name it */
		for (u32 i = 0; i < s->np; i++) {
			SigParam *sp = &sparams.v[s->pstart + i];
			if (sp->decl == NONE || sp->decl >= decls.n) continue;
			if (i == 0 && dd->shared) continue;   /* the first parameter's type picks among the functions of its name */
			if (decls.v[sp->decl].flags & (DF_READ | DF_OWNPARAM)) continue;
			if (is_ignored_name(sp->name) || TK(sp->type) == TY_BAD || lint_off(sp->tok)) continue;
			if (fi && lint_other_instance_reads(fi, i)) continue;
			if (quiet < 0) {
				if (!generic_names_made) { lint_generic_names(&generic_names); generic_names_made = 1; }
				quiet = lint_os_file(dd->tok) || u32map_get(&generic_names, decl_node_name(dd->node)) != NONE;
			}
			if (quiet || !lint_first(sp->tok)) continue;
			warn_at(sp->tok, "parameter %s of %s is never used: remove it, or name it _", str_of(sp->name), str_of(decl_node_name(dd->node)));
		}
	}
	free(generic_names.slots);
}
