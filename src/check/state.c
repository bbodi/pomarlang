/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Function state: scopes, reachability, and the ownership bitset.
 * ====================================================================== */

typedef struct { StrId name; u32 decl; } Local;
static VEC(Local) locals;
static VEC(u32) scope_marks;

static Sig *fsig;               /* function being checked; sigs grows when a generic is instantiated, so mid-body read sigs.v[fsig_id] */
static u32 fsig_id;
static TypeId fret;
static int reach;               /* current point is reachable */

/* ---- temporaries ----
   Short arrays a check needs while it recurses: taken from chunks that never move, given back in
   the order opposite to taking, by releasing a mark */
#define TMP_CHUNK 16384   /* words */
typedef struct { u32 chunk, used; } TmpMark;
static VEC(u32 *) tmp_chunks;
static VecU32 tmp_caps;
static u32 tmp_chunk, tmp_used;
static TmpMark tmp_mark(void) { TmpMark m = {tmp_chunk, tmp_used}; return m; }
static void tmp_release(TmpMark m) { tmp_chunk = m.chunk; tmp_used = m.used; }
/* words zeroed u32s */
static u32 *tmp_take(u32 words) {
	while (tmp_chunk < tmp_chunks.n && tmp_used + words > tmp_caps.v[tmp_chunk]) { tmp_chunk++; tmp_used = 0; }
	if (tmp_chunk == tmp_chunks.n) {
		u32 cap = words > TMP_CHUNK ? words : TMP_CHUNK;
		vpush(tmp_chunks, xrealloc(NULL, cap * sizeof(u32))); vpush(tmp_caps, cap);
	}
	u32 *p = tmp_chunks.v[tmp_chunk] + tmp_used;
	tmp_used += words;
	memset(p, 0, words * sizeof(u32));
	return p;
}

/* ---- ownership paths ---- */
typedef struct { u32 parent, end; TypeId type; StrId name; u32 decl; } Path;
static VEC(Path) paths;
static VEC(u64) consumed_bits;             /* consumed bits of the current point */

/* a snapshot of st: its words are in snaps from at on. snaps is emptied at each function, so a
   Snap is dead once its function is checked */
typedef struct { u32 at, n; } Snap;
static VEC(u64) snaps;
/* two bits per path: bit 2p says consumed, bit 2p+1 says consumed as a whole (moved
   or released), not only through its own parts; plain fields stay readable in the
   second case only */
static Snap snap_take(void) {
	Snap s; s.n = paths.n; s.at = snaps.n; u32 nw = (2 * paths.n + 63) / 64;
	vgrow(snaps, nw);
	if (nw) memcpy(snaps.v + s.at, consumed_bits.v, nw * 8);   /* no paths yet: both may still be NULL */
	snaps.n += nw; return s;
}
static void snap_restore(Snap s) {
	u32 nw = (2 * s.n + 63) / 64;
	if (nw) memcpy(consumed_bits.v, snaps.v + s.at, nw * 8);
	/* paths created after the snapshot keep their own bits; they are out of scope */
}
/* the last snapshot taken gives its words back; any other waits for the next function */
static void snap_free(Snap *s) { if (s->at + (2 * s->n + 63) / 64 == snaps.n) snaps.n = s->at; }
static int rawbit(u32 i) { return (consumed_bits.v[i / 64] >> (i % 64)) & 1; }
static void setraw(u32 i, int v) { if (v) consumed_bits.v[i / 64] |= 1ull << (i % 64); else consumed_bits.v[i / 64] &= ~(1ull << (i % 64)); }
static int bit(u32 p) { return rawbit(2 * p); }
static int whole(u32 p) { return rawbit(2 * p + 1); }
static int snap_bit(Snap *s, u32 p) { return (snaps.v[s->at + (2 * p) / 64] >> ((2 * p) % 64)) & 1; }
static void setbit(u32 p, int v) { setraw(2 * p, v); if (!v) setraw(2 * p + 1, 0); }
static void setwhole(u32 p) { setraw(2 * p, 1); setraw(2 * p + 1, 1); }

static u32 add_path(u32 parent, TypeId type, StrId name, u32 decl) {
	Path p = {parent, 0, type, name, decl};
	vpush(paths, p);
	u32 id = paths.n - 1;
	while (consumed_bits.n * 64 < 2 * paths.n) vpush(consumed_bits, 0);
	setbit(id, 0);
	if (TK(type) == TY_STRUCT && !type_cycle) {   /* a struct holding itself has no end */
		Type *t = &types.v[type];
		for (u32 i = 0; i < t->count; i++) {
			TField f = tfields.v[types.v[type].fields + i];
			if (type_is_own(f.type)) add_path(id, f.type, f.name, decl);
		}
	}
	paths.v[id].end = paths.n;
	return id;
}

static const char *path_name(u32 p) {
	static char buf[512];
	u32 chain[32]; int n = 0;
	for (u32 q = p; q != NONE && n < 32; q = paths.v[q].parent) chain[n++] = q;
	buf[0] = 0;
	for (int i = n - 1; i >= 0; i--) {
		if (i != n - 1) strncat(buf, ".", sizeof buf - strlen(buf) - 1);
		strncat(buf, str_of(paths.v[chain[i]].name), sizeof buf - strlen(buf) - 1);
	}
	return buf;
}

/* first live leaf under p, for messages */
static u32 first_live(u32 p) {
	for (u32 q = p + 1; q < paths.v[p].end; q++) if (!bit(q) && paths.v[q].end == q + 1) return q;
	return p;
}
static int any_consumed(u32 p) { for (u32 q = p; q < paths.v[p].end; q++) if (bit(q)) return 1; return 0; }

static void propagate_up(u32 p) {
	u32 q = paths.v[p].parent;
	while (q != NONE) {
		int all = 1;
		for (u32 c = q + 1; c < paths.v[q].end; c = paths.v[c].end) if (!bit(c)) { all = 0; break; }
		if (!all) break;
		setbit(q, 1);
		q = paths.v[q].parent;
	}
}

static void path_consume(u32 p, u32 tok) {
	if (!reach) return;
	if (bit(p)) { error_at(tok, "use of consumed path %s", path_name(p)); return; }
	if (any_consumed(p)) { error_at(tok, "%s is partially consumed", path_name(p)); return; }
	for (u32 q = p; q < paths.v[p].end; q++) setwhole(q);
	propagate_up(p);
}
static void path_use(u32 p, int exact, u32 tok) {
	if (!reach) return;
	/* a plain field of a value whose own parts were all taken out is still readable */
	if (!exact && bit(p) && !whole(p)) return;
	if (bit(p)) { error_at(tok, "use of consumed path %s", path_name(p)); return; }
	if (exact && any_consumed(p)) error_at(tok, "%s is partially consumed", path_name(p));
}
static void path_assign(u32 p, u32 tok) {
	if (!reach) return;
	for (u32 q = p; q < paths.v[p].end; q++) if (!bit(q) && paths.v[q].end == q + 1) {
		error_at(tok, "assignment would drop live own value %s", path_name(q));
		break;
	}
	for (u32 q = p; q < paths.v[p].end; q++) setbit(q, 0);
	for (u32 q = paths.v[p].parent; q != NONE; q = paths.v[q].parent) setbit(q, 0);
}

/* the functions that take t as an own parameter, into buf: those this module can call (sees[mod] 2 for
   its own, 1 for pub ones), or with hidden, the pub ones of modules it does not import */
static int add_consumers(TypeId t, const u8 *sees, int hidden, char *buf, size_t *l, size_t cap, int *more) {
	int shown = 0;
	for (u32 s = 0; s < sigs.n; s++) {
		Sig *sg = &sigs.v[s];
		if (sg->decl == NONE || decls.v[sg->decl].kind != D_FN || (decls.v[sg->decl].flags & DF_INSTANCE)) continue;
		if (fsig && sg->decl == sigs.v[fsig_id].decl) continue;   /* not itself: the value is released here */
		u32 dm = decls.v[sg->decl].mod;
		int pub = (decls.v[sg->decl].flags & DF_PUB) != 0;
		if (hidden ? sees[dm] || !pub : !sees[dm] || (sees[dm] == 1 && !pub)) continue;
		for (u32 i = 0; i < sg->np; i++) {
			SigParam *sp = &sparams.v[sg->pstart + i];
			if (sp->type != t) continue;
			if (shown < 6) {
				const char *mn = dm == cur_mod ? NULL : hidden ? str_of(mods.v[dm].name) : mod_shown(dm);
				buf_addf(buf, cap, l, "%s%s%s%s(own %s)", shown ? ", " : "", mn ? mn : "", mn ? "::" : "",
					str_of(decls.v[sg->decl].name), str_of(sp->name));
				shown++;
			} else (*more)++;
			break;
		}
	}
	return shown;
}

/* after "x not consumed": the functions that take x's type as an own parameter */
static void list_consumers(TypeId t, u32 tok) {
	char buf[1024]; size_t l = 0; int more = 0;
	buf[0] = 0;
	u8 *sees = xcalloc(mods.n);
	sees[cur_mod] = 2;
	for (u32 d = 0; d < decls.n; d++)
		if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == cur_mod && decls.v[d].aux < mods.n) sees[decls.v[d].aux] = 1;
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 m = prelude_modules[i].mod;
		if (m < mods.n && !sees[m]) sees[m] = 1;
	}
	int shown = add_consumers(t, sees, 0, buf, &l, sizeof buf, &more);
	int k = TK(t);
	if (k == TY_ARRAY && shown < 6) buf_addf(buf, sizeof buf, &l, "%sfor x in consume(own ...), for x in free(own ..., mut allocator)", shown++ ? ", " : "");
	if (k == TY_RESULT || k == TY_OPT) buf_addf(buf, sizeof buf, &l, "%sif let x = own ..., own ... orelse", shown++ ? ", " : "");
	if (k == TY_THREAD) buf_addf(buf, sizeof buf, &l, "%sthread::join(own ...)", shown++ ? ", " : "");
	if (k == TY_CHANNEL) buf_addf(buf, sizeof buf, &l, "%sfor message in consume(own ...)", shown++ ? ", " : "");
	int hidden = 0;
	if (!shown) shown = hidden = add_consumers(t, sees, 1, buf, &l, sizeof buf, &more);
	free(sees);
	if (!shown) { note_at(tok, "nothing takes %s as own: end it with #unsafe forget(own x) where it is released", type_str_bare(t)); return; }
	if (more) buf_addf(buf, sizeof buf, &l, ", and %d more", more);
	note_at(tok, "%s is consumed by: %s%s", type_str(t), buf, hidden ? ", in a module not imported here" : "");
}

/* own bindings of the scopes from `mark` up must be consumed */
static u32 orelse_up = NONE;   /* the return token of the bare x orelse return being checked */
static void check_consumed_from(u32 mark, u32 tok, const char *where) {
	if (!reach) return;
	for (u32 i = mark; i < locals.n; i++) {
		Decl *d = &decls.v[locals.v[i].decl];
		if ((d->kind == D_LOCAL || d->kind == D_PARAM) && d->aux != NONE && !(d->flags & DF_BORROW)) {
			u32 p = d->aux;
			if (!bit(p)) {
				u32 l = first_live(p);
				error_at(tok, "%s not consumed %s", path_name(l), where);
				note_at(d->tok, "%s is declared here", str_of(d->name));
				list_consumers(paths.v[l].type, tok);
				if (tok == orelse_up) note_at(tok, "orelse return has no place for that: write orelse err { ...; return err } and consume %s there", path_name(l));
			}
		}
	}
}

/* ---- scopes and locals ---- */

static void scope_push(void) { vpush(scope_marks, locals.n); }
static u32 plain_own_said = NONE;   /* the token of an own mark a call already reported as plain */

#define RESULT_DROPPED "a value that may be an error must be handled: orelse, if let, or return it; use let _ = ... to discard it"
#define VOID_RESULT_DROPPED "this may fail and must be handled: orelse, or return it; use let _ = ... to discard it"

/* T | E, or an optional of one: plain when its parts are, and still not to be dropped unlooked at */
static int is_result_type(TypeId t) {
	while (TK(t) == TY_OPT) t = types.v[t].a;
	return TK(t) == TY_RESULT;
}
/* an expression statement of type t that must not be dropped */
static int must_handle(TypeId t) { return is_result_type(t); }
static const char *result_dropped(TypeId t) {
	while (TK(t) == TY_OPT) t = types.v[t].a;
	return type_void_result(t) ? VOID_RESULT_DROPPED : RESULT_DROPPED;
}

static u32 fn_errors_before;   /* n_errors when the function being checked began: after an error of its own, no lint */
static void lint_unread(u32 d);
/* a binding nothing read: a plain T | E bound and never named again was dropped as surely as an unbound one; any
   other is a lint */
static NOINLINE void binding_unread(u32 decl) {
	Decl *d = &decls.v[decl];
	if (d->kind == D_LOCAL && d->aux == NONE && is_result_type(d->type))
		error_at(d->tok, "%s may be an error and is never handled: orelse, %sor return it; use let _ = ... to discard it", str_of(d->name), type_void_result(d->type) ? "" : "if let, ");
	else lint_unread(decl);
}
static void result_unhandled(u32 mark) {
	for (u32 i = mark; i < locals.n; i++) if (!(decls.v[locals.v[i].decl].flags & DF_READ)) binding_unread(locals.v[i].decl);
}

static void scope_pop(u32 tok) {
	u32 mark = scope_marks.v[--scope_marks.n];
	check_consumed_from(mark, tok, "at end of scope");
	result_unhandled(mark);
	locals.n = mark;
}

static u32 declare_local(int kind, StrId name, TypeId type, u32 tok, int flags) {
	u32 d = new_decl(kind, cur_mod, name, NONE, tok);
	decls.v[d].type = type;
	decls.v[d].flags = flags;
	if (type_is_own(type) && !(flags & DF_BORROW)) decls.v[d].aux = add_path(NONE, type, name, d);
	Local l = {name, d};
	vpush(locals, l);
	return d;
}

static u32 lookup_local(StrId name) {
	for (u32 i = locals.n; i-- > 0;) if (locals.v[i].name == name) return locals.v[i].decl;
	return NONE;
}

/* A use in a block is a locals entry with this name, which no identifier has, and the D_IMPORT decl it
   names: it ends with its scope, and the own-value checks skip it. */
#define USE_NAME NONE

static void use_try(u32 target, StrId name, u32 tok, u32 *found) {
	u32 d = module_lookup(target, name);
	if (d == NONE || !((decls.v[d].flags & DF_PUB) || decls.v[d].shared)) return;   /* a shared name: the call picks one, and checks that one is pub */
	int k = decls.v[d].kind;
	if (k != D_FN && k != D_EXTERN && k != D_TYPE && k != D_STATIC) return;
	if (*found != NONE && *found != d) {
		if (tok != NONE) {
			const char *a = mod_shown(decls.v[*found].mod), *b = mod_shown(target);
			error_at(tok, "%s is in both %s and %s, which are used here: write %s::%s or %s::%s", str_of(name), a, b, a, str_of(name), b, str_of(name));
		}
		return;
	}
	*found = d;
}

/* the decl a bare name finds through the uses module mod has in scope, or NONE */
static COLD u32 use_lookup(u32 mod, StrId name, u32 tok) {
	u32 found = NONE;
	if (!block_uses && !mod_has_use[mod]) return NONE;
	if (block_uses) for (u32 i = locals.n; i-- > use_floor;) {
		if (locals.v[i].name != USE_NAME) continue;
		Decl *u = &decls.v[locals.v[i].decl];
		if (u->mod == mod) use_try(u->aux, name, tok, &found);
	}
	if (mod_has_use[mod]) for (u32 i = 0; i < mod_uses.n; i++) if (mod_uses.v[i].owner == mod) use_try(mod_uses.v[i].target, name, tok, &found);
	return found;
}

/* ---- hints: what to write instead, and "did you mean" ---- */

/* "p: *mut Player", what a parameter needs to be written through: its type behind *mut, or the pointee's for a *T */
static COLD const char *param_mut_hint(u32 d) {
	static char buf[200];
	TypeId t = decls.v[d].type;
	if (t != NONE && TK(t) == TY_PTR && !types.v[t].b) t = types.v[t].a;
	snprintf(buf, sizeof buf, "%s: *mut %s", str_of(decls.v[d].name), t == NONE || t == TYPE_BAD ? "T" : type_str(t));
	return buf;
}

/* a parameter of type []mut T declared without mut: "mut xs: []mut T", the fix its message shows; NULL for any other */
static COLD const char *slice_param_hint(u32 d) {
	static char buf[200];
	TypeId t = decls.v[d].type;
	if (decls.v[d].kind != D_PARAM || t == NONE || TK(t) != TY_SLICE || types.v[t].b != 1) return NULL;
	snprintf(buf, sizeof buf, "mut %s: []mut %s", str_of(decls.v[d].name), type_str(types.v[t].a));
	return buf;
}

static StrId node_text(u32 n, int whole);
static int node_tokens(u32 n, u32 *lo, u32 *hi);
static int tk_open(u32 t);
static int tk_close(u32 t);
static void span_of(u32 n, u32 *lo, u32 *hi);
static void check_case_cover(void);
static COLD const char *arg_text(u32 n);
/* the source text of an argument, for a hint that shows the fix: "write add(&mut inv)"; x when there is none */
static COLD const char *arg_text(u32 n) {
	if (NK(n) == N_MARK || NK(n) == N_ADDR) n = NA(n);
	StrId t = node_text(n, 0);
	return t == NONE ? "x" : str_of(t);
}

/* node_text as a C string, or dflt when the node has no source text (broken code) */
static COLD const char *node_str(u32 n, int whole, const char *dflt) {
	StrId t = node_text(n, whole);
	return t == NONE ? dflt : str_of(t);
}

/* "did you mean": the closest name in scope of the wanted kind, for an unknown-name error */
typedef struct { const char *want; u32 wl, best; StrId pick; } Near;
static u32 edit_dist(const char *a, u32 al, const char *b, u32 bl, u32 cap) {
	u32 r0[64], r1[64], r2[64];   /* two rows back, the last row, this row */
	if (al >= 64 || bl >= 64) return cap + 1;
	for (u32 j = 0; j <= bl; j++) r1[j] = j;
	for (u32 i = 1; i <= al; i++) {
		u32 lo = r2[0] = i;
		for (u32 j = 1; j <= bl; j++) {
			u32 v = r1[j - 1] + (a[i - 1] != b[j - 1]);
			if (r1[j] + 1 < v) v = r1[j] + 1;
			if (r2[j - 1] + 1 < v) v = r2[j - 1] + 1;
			/* two letters swapped (hael, heal) count as one edit */
			if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && r0[j - 2] + 1 < v) v = r0[j - 2] + 1;
			r2[j] = v;
			if (v < lo) lo = v;
		}
		if (lo > cap) return cap + 1;   /* the row's minimum only grows */
		memcpy(r0, r1, (bl + 1) * sizeof *r0);
		memcpy(r1, r2, (bl + 1) * sizeof *r1);
	}
	return r1[bl];
}
static void near_try(Near *nr, StrId cand) {
	if (cand == NONE) return;
	const char *s = str_of(cand);
	if (s[0] == '#') return;   /* not a name source can write */
	u32 sl = (u32)strlen(s);
	if (sl + 2 < nr->wl || nr->wl + 2 < sl) {
		/* one name is the other plus a word: bytes and as_bytes, trim_space and trim */
		const char *w = nr->want; u32 wl = nr->wl;
		int joined = (sl > wl && ((s[sl - wl - 1] == '_' && !memcmp(s + sl - wl, w, wl)) || (s[wl] == '_' && !memcmp(s, w, wl))))
			|| (wl > sl && ((w[wl - sl - 1] == '_' && !memcmp(w + wl - sl, s, sl)) || (w[sl] == '_' && !memcmp(w, s, sl))));
		if (joined && nr->best > 1) { nr->best = 1; nr->pick = cand; }
		return;
	}
	u32 d = edit_dist(nr->want, nr->wl, s, sl, nr->best - 1);
	if (d > 0 && d < nr->best) { nr->best = d; nr->pick = cand; }
}
static void near_mod(Near *nr, u32 mod, int kind, int pub_only) {
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->mod != mod || (dd->flags & DF_INSTANCE) || (pub_only && !(dd->flags & DF_PUB))) continue;
		int k = dd->kind;
		if (kind == NEAR_TYPE ? k != D_TYPE : kind == NEAR_FN ? k != D_FN && k != D_EXTERN : kind == NEAR_MODULE ? k != D_IMPORT :
				kind == NEAR_CTOR ? k != D_FN : k != D_FN && k != D_EXTERN && k != D_STATIC) continue;
		if (module_lookup(mod, dd->name) != (int)d) continue;   /* only the module's own top-level names */
		if (strchr(str_of(dd->name), '.')) continue;   /* fn Point.zero is named through its type, near_type_fn */
		near_try(nr, dd->name);
	}
}
/* a search for name: 0 when the name is too short to guess at */
static int near_begin(Near *nr, StrId name) {
	nr->want = str_of(name); nr->wl = (u32)strlen(nr->want); nr->pick = NONE;
	u32 cap = nr->wl / 3; if (cap > 2) cap = 2;   /* short names need a closer match, two letters none */
	nr->best = cap + 1;
	return cap != 0;
}
/* ", did you mean x?" or "" (a static buffer) */
static COLD const char *near_end(Near *nr) {
	static char buf[300];
	if (nr->pick == NONE) return "";
	snprintf(buf, sizeof buf, ", did you mean %s?", str_of(nr->pick));
	return buf;
}
/* Point.zreo: the closest function declared on Point in mod */
static COLD const char *near_type_fn(StrId fname, u32 mod, StrId ty) {
	Near nr;
	if (!near_begin(&nr, fname)) return "";
	const char *t = str_of(ty);
	size_t tl = strlen(t);
	for (u32 d = 0; d < decls.n; d++) {
		const char *nm = str_of(decls.v[d].name);
		if (decls.v[d].mod != mod || decls.v[d].kind != D_FN || (decls.v[d].flags & DF_INSTANCE)) continue;
		if (!strncmp(nm, t, tl) && nm[tl] == '.') near_try(&nr, intern_c(nm + tl + 1));
	}
	near_mod(&nr, mod, NEAR_CTOR, mod != cur_mod);
	return near_end(&nr);
}
/* zero(...) where mod has fn Point.zero: ", it is declared on Point: write Point.zero(...)" (qual:: in front from
   another module), or "" (a static buffer) */
static COLD const char *type_fn_hint(StrId name, u32 mod, StrId qual) {
	static char buf[400];
	const char *want = str_of(name);
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->mod != mod || dd->kind != D_FN || (dd->flags & DF_INSTANCE) || (mod != cur_mod && !(dd->flags & DF_PUB))) continue;
		const char *dot = strchr(str_of(dd->name), '.');
		if (!dot || strcmp(dot + 1, want)) continue;
		snprintf(buf, sizeof buf, ", it is declared on %.*s: write %s%s%s(...)", (int)(dot - str_of(dd->name)), str_of(dd->name),
			qual != NONE ? str_of(qual) : "", qual != NONE ? "::" : "", str_of(dd->name));
		return buf;
	}
	return "";
}
/* the same hint for a type of an imported module: ", it is declared on Config: write cfg::Config.parse(...)" */
static COLD const char *imported_type_fn_hint(StrId name) {
	for (u32 d = 0; d < decls.n; d++) if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == cur_mod) {
		const char *hint = type_fn_hint(name, decls.v[d].aux, decls.v[d].name);
		if (*hint) return hint;
	}
	return "";
}
/* the closest field name of struct t */
static COLD const char *near_field(TypeId t, StrId name) {
	Near nr;
	if (TK(t) != TY_STRUCT || !near_begin(&nr, name)) return "";
	for (u32 i = 0; i < types.v[t].count; i++) near_try(&nr, tfields.v[types.v[t].fields + i].name);
	return near_end(&nr);
}
/* the closest parameter name of signature sg */
static COLD const char *near_param(u32 pstart, u32 np, StrId name) {
	Near nr;
	if (!near_begin(&nr, name)) return "";
	for (u32 j = 0; j < np; j++) near_try(&nr, sparams.v[pstart + j].name);
	return near_end(&nr);
}
/* the closest function name a dot-call on a value of type rt could reach: this module's, the type's module's, the builtins' */
static COLD const char *near_dot(StrId name, TypeId rt) {
	Near nr;
	if (!near_begin(&nr, name)) return "";
	TypeId t = TK(rt) == TY_PTR ? types.v[rt].a : rt;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	if (TK(t) == TY_OPT || TK(t) == TY_RESULT) t = types.v[t].a;   /* the names are the payload's */
	near_mod(&nr, cur_mod, NEAR_FN, 0);
	u32 tm = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
	if (tm != NONE && tm != cur_mod) near_mod(&nr, tm, NEAR_FN, 1);
	else for (int b = 1; b < BI_WITH_CAP; b++) if (b != BI_MOVE_OUT) near_try(&nr, bi_ids[b]);
	return near_end(&nr);
}

/* mod is where the name was looked up */
static COLD const char *did_you_mean(StrId name, int kind, u32 mod) {
	Near nr;
	if (!near_begin(&nr, name)) return "";
	if (kind == NEAR_VALUE && mod == cur_mod) for (u32 i = locals.n; i-- > 0;) if (locals.v[i].name != USE_NAME) near_try(&nr, locals.v[i].name);
	near_mod(&nr, mod, kind, mod != cur_mod);
	if (kind == NEAR_MODULE) {
		for (u32 i = 0; i < PRE_COUNT; i++) near_try(&nr, prelude_modules[i].qualifier);
	}
	if (mod == cur_mod) {
		if (prelude_string_mod < mods.n && kind != NEAR_MODULE && kind != NEAR_CTOR) near_mod(&nr, prelude_string_mod, kind, 1);
		if (kind == NEAR_TYPE) {
			StrId bt[] = {S_Maybe, S_Str, S_String, S_Array, S_Slice, S_Map, S_Nothing, S_Never, S_NoCopy};
			for (u32 i = 0; i < sizeof bt / sizeof *bt; i++) near_try(&nr, bt[i]);
		} else if (kind != NEAR_MODULE && kind != NEAR_CTOR) for (int b = 1; b < BI_WITH_CAP; b++) if (b != BI_MOVE_OUT) near_try(&nr, bi_ids[b]);
		if (block_uses) for (u32 i = locals.n; i-- > use_floor;) {
			if (locals.v[i].name != USE_NAME) continue;
			Decl *u = &decls.v[locals.v[i].decl];
			if (u->mod == mod) near_mod(&nr, u->aux, kind, 1);
		}
		if (mod_has_use && mod_has_use[mod]) for (u32 i = 0; i < mod_uses.n; i++) if (mod_uses.v[i].owner == mod) near_mod(&nr, mod_uses.v[i].target, kind, 1);
	}
	return near_end(&nr);
}

/* ---- use: the names a module takes from another ---- */

/* A name both in the module and in a module it uses is an error at the use, never a silent pick: so a
   lookup tries the uses only after the module's own names missed. mod_pub lists each module's pub
   names, built at the first use. */
static VecU32 *mod_pub;
static u32 mod_pub_n;
static COLD void use_clashes(u32 owner, u32 target, u32 tok) {
	if (!mod_pub) {
		mod_pub_n = mods.n + 1;
		mod_pub = xcalloc(sizeof(VecU32) * mod_pub_n);
		for (u32 d = 0; d < decls.n; d++) {
			int k = decls.v[d].kind;
			if ((k == D_FN || k == D_EXTERN || k == D_TYPE || k == D_STATIC) && (decls.v[d].flags & DF_PUB) &&
					!(decls.v[d].flags & DF_INSTANCE) && decls.v[d].mod < mods.n)
				vpush(mod_pub[decls.v[d].mod], d);
		}
	}
	for (u32 i = 0; i < mod_pub[target].n; i++) {
		u32 d = mod_pub[target].v[i];
		StrId name = decls.v[d].name;
		u32 c = module_lookup(owner, name);
		if (c == NONE || decls.v[c].kind == D_IMPORT) continue;
		error_at(tok, "%s is declared in this module and in %s: rename this one, or write %s::%s without the use", str_of(name),
			mod_shown(target), mod_shown(target), str_of(name));
	}
}

/* use a, b: in a block, for the rest of the block; top level, for the whole module */
static COLD void declare_use(u32 n, u32 owner, int top) {
	for (u32 i = 0; i < NB(n); i++) {
		u32 tok = extra.v[NA(n) + i];
		u32 m = lookup_import(owner, TOKSTR(tok), tok);
		if (m == NONE) continue;
		use_clashes(owner, m, tok);
		if (top) {
			ModUse mu = {owner, m, tok};
			vpush(mod_uses, mu);
			mod_has_use[owner] = 1;
		} else {
			u32 d = new_decl(D_IMPORT, owner, TOKSTR(tok), NONE, tok);
			decls.v[d].aux = m;
			Local l = {USE_NAME, d};
			vpush(locals, l);
			block_uses++;
		}
	}
}

/* loops */
enum { LK_LOOP, LK_BLOCK };
typedef struct {
	int kind;
	StrId label;
	u32 locals_mark;
	Snap entry;
	Snap brk; int has_brk;
	int is_while;          /* the loop has an exit test: exit state is the entry state */
	int own_block;         /* a #block with own parameters */
	StrId block_fn;        /* the function the block is passed to */
	const char *block_nobreak;   /* why break cannot leave that call, or NULL */
	TypeId block_ret;
	u32 source;            /* the place of the container a for iterates, NONE for any other loop */
	u8 leaving;            /* a jump after the statement being checked always leaves the loop: it reads source no more */
} LoopCtx;
static VEC(LoopCtx) loops;

static void loop_state_check(LoopCtx *lc, u32 tok, const char *what) {
	if (!reach) return;
	for (u32 p = 0; p < lc->entry.n; p++) if (snap_bit(&lc->entry, p) != bit(p)) {
		if (bit(p)) error_at(tok, "%s body consumes outer path %s", what, path_name(p));
		else error_at(tok, "%s body revives outer path %s", what, path_name(p));
		break;
	}
}
