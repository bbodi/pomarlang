/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Declarations: each module's names are collected, then the type
 * declarations and the signatures are resolved.
 * ====================================================================== */

/* ---- collection ---- */

/* the std files that declare builtins, by name */
enum { SK_NONE, SK_STR, SK_ARRAY, SK_MAP, SK_STRING, SK_CORE, SK_MEM, SK_WEB, SK_THREAD, SK_BUILD, SK_HEAP, SK_OTHER };
static int std_kind(u32 mi) {
	if (!mods.v[mi].is_std) return SK_NONE;
	static const char *names[] = {"str", "array", "map", "string", "core", "mem", "web", "thread", "build", "heap"};
	const char *n = str_of(mods.v[mi].std_name);
	for (int i = 0; i < (int)(sizeof names / sizeof *names); i++) if (!strcmp(n, names[i])) return SK_STR + i;
	return SK_OTHER;
}

/* #builtin struct: no fields, the compiler binds it to its own type and supplies the layout. Only std
   declares them, and only these: Str and String (fixed type ids), Array, Map, Thread and Channel (generic). */
static int bind_builtin_struct(u32 d, u32 n, int sk) {
	StrId name = decls.v[d].name;
	const char *nm = str_of(name);
	u32 grec, gft;
	int generic = generic_params(n, &grec, &gft);
	u32 np = generic ? extra.v[grec] : 0;
	int ok = NK(n) == N_STRUCT;
	if (ok && sk == SK_STR && !strcmp(nm, "Str") && !generic) { decls.v[d].type = TYPE_STR; types.v[TYPE_STR].decl = d; return 1; }
	if (ok && sk == SK_STRING && !strcmp(nm, "String") && !generic) { decls.v[d].type = TYPE_STRING; types.v[TYPE_STRING].decl = d; string_decl = d; return 1; }
	if (ok && sk == SK_CORE && !strcmp(nm, "NoCopy") && !generic) { decls.v[d].type = TYPE_NOCOPY; types.v[TYPE_NOCOPY].decl = d; return 1; }
	u32 *slot = NULL; int kind = 0;
	if (ok && sk == SK_ARRAY && !strcmp(nm, "Array") && np == 1) { slot = &array_decl; kind = TY_ARRAY; }
	else if (ok && sk == SK_ARRAY && !strcmp(nm, "Slice") && np == 2) { slot = &slice_decl; kind = TY_SLICE; }
	else if (ok && sk == SK_MAP && !strcmp(nm, "Map") && np == 2) { slot = &map_decl; kind = TY_MAP; }
	else if (ok && sk == SK_THREAD && !strcmp(nm, "Thread") && np == 1) { slot = &thread_decl; kind = TY_THREAD; }
	else if (ok && sk == SK_THREAD && !strcmp(nm, "Channel") && np == 1) { slot = &channel_decl; kind = TY_CHANNEL; }
	if (!slot) { error_at(NT(n), "the compiler has no builtin type %s%s", nm, generic ? "" : " (or not with these type parameters)"); return 0; }
	*slot = d;
	/* types made before the declaration was known */
	for (u32 t = 0; t < types.n; t++) if (TK(t) == kind && types.v[t].decl == NONE) types.v[t].decl = d;
	return 1;
}

/* the builtin a #builtin fn of this std file stands for, or 0. Names are the table's, except the few
   that are not identifiers there, and the thread module's, which share names with Map's and Array's. */
static int builtin_for(int sk, StrId name) {
	const char *nm = str_of(name);
	if (sk == SK_MEM) return mem_builtin(name);
	if (!strcmp(nm, "ensure_cap")) return BI_ENSURE_CAP;
	if (!strcmp(nm, "try_push")) return BI_TRY_PUSH;
	if (!strcmp(nm, "try_push_str")) return BI_TRY_PUSH_STR;
	if (!strcmp(nm, "try_insert_at")) return BI_TRY_INSERT_AT;
	if (!strcmp(nm, "try_resize")) return BI_TRY_RESIZE;
	if (!strcmp(nm, "try_put")) return BI_TRY_PUT;
	if ((sk == SK_MAP || sk == SK_ARRAY) && !strcmp(nm, "free")) return BI_FREE;
	if (sk == SK_BUILD) { have_build = 1; return !strcmp(nm, "flag") ? BI_BUILD_FLAG : 0; }   /* std/build is loaded */
	if (sk == SK_THREAD) {
		static const struct { const char *n; int bi; } th[] = {
			{"spawn", BI_THREAD_SPAWN}, {"join", BI_THREAD_JOIN}, {"detach", BI_THREAD_DETACH}, {"make", BI_CHAN_MAKE}, {"send", BI_CHAN_SEND}, {"recv", BI_CHAN_RECV},
			{"try_recv", BI_CHAN_TRY_RECV}, {"close", BI_CHAN_CLOSE}, {"len", BI_CHAN_LEN}, {"each", BI_CHAN_EACH},
		};
		for (u32 i = 0; i < sizeof th / sizeof *th; i++) if (!strcmp(nm, th[i].n)) return th[i].bi;
		return 0;
	}
	if (!strcmp(nm, "with_cap")) return BI_WITH_CAP;
	if (!strcmp(nm, "with_len")) return BI_WITH_LEN;
	if (!strcmp(nm, "ptr")) return BI_PTR;
	if (!strcmp(nm, "from_ptr")) return BI_FROM_PTR;
	/* Str.as_bytes is a view, Array.as_bytes a *u8 for C */
	if (!strcmp(nm, "as_bytes")) return (sk == SK_STR || sk == SK_STRING) ? BI_STR_AS_BYTES : BI_AS_BYTES;
	if (!strcmp(nm, "as_bytes_mut")) return BI_AS_BYTES_MUT;
	if (!strcmp(nm, "byte_size")) return BI_BYTE_SIZE;
	for (int b = 1; b < BI_WITH_CAP; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) return b;
	return 0;
}

/* #builtin fn: no body, the compiler runs its own code for the call. Only std has them. */
static void bind_builtin_fn(u32 d, u32 n, int sk) {
	StrId name = TOKSTR(NT(n));   /* fn Array.with_cap: the builtin is with_cap */
	int bi = builtin_for(sk, name);
	if (!bi) { error_at(NT(n), "the compiler has no builtin %s for this module", str_of(name)); return; }
	decls.v[d].flags |= DF_BUILTIN; decls.v[d].aux2 = (u32)bi;
}

/* " in file.pmr" when the earlier declaration is in another file of the module */
static const char *other_file(int d, u32 tok) {
	static char buf[4200];
	u32 f = toks.v[decls.v[d].tok].mod;
	if (f == toks.v[tok].mod) return "";
	snprintf(buf, sizeof buf, " in %s", mods.v[f].path);
	return buf;
}

static VecU32 pending_uses;   /* top-level use nodes, declared once every file's imports are in */

/* Point.zero, the name fn zero declared on type Point goes by: whole, however long the two are */
StrId type_fn_name(StrId type, StrId fn) {
	return joined_name(type, '.', fn);
}
/* a declaration's name: zero, or Point.zero for fn Point.zero, a function declared on a type */
StrId decl_node_name(u32 n) {
	if (NK(n) != N_FN || !NB(n)) return TOKSTR(NT(n));
	return type_fn_name(TOKSTR(NB(n)), TOKSTR(NT(n)));
}

/* the type name a function's first parameter is spelled with, Bag for b: *mut Bag: the functions of a
   module that share a name are told apart by it. NONE for no parameter, a type parameter, an unnamed type */
static COLD StrId fn_shared_type(u32 n) {
	u32 rec = NA(n);
	if (NK(n) != N_FN || NB(n) || NX(n) == FN_DECL || extra.v[rec + 1] == 0) return NONE;
	/* len has a named Slice receiver and an ordinary overload for UncheckedSlice. */
	if (NX(n) == FN_BUILTIN && TOKSTR(NT(n)) != S_len) return NONE;
	u32 tn = NA(extra.v[extra.v[rec]]);
	while (NK(tn) == N_TY_PTR) tn = NA(tn);
	if (NK(tn) == N_TY_NUM) return types.v[num_type_of_kw(NX(tn))].name;
	if (NK(tn) == N_TY_OPT) return intern_c("Maybe");
	if (NK(tn) != N_TY_NAME) return NONE;
	StrId nm = extra.v[NB(tn) + 1];
	u32 prec, ft;
	if (generic_params(n, &prec, &ft)) for (u32 i = 0; i < extra.v[prec]; i++) if ((extra.v[prec + 1 + i] & TPARAM_NAME) == nm) return NONE;
	return nm;
}

/* TPARAM_OWN or TPARAM_PLAIN for a #builtin fn whose type parameters say [own T] or [plain T], else 0 */
static COLD u32 builtin_case(u32 n) {
	u32 prec, ft, out = 0;
	if (NK(n) != N_FN || NX(n) != FN_BUILTIN || !generic_params(n, &prec, &ft)) return 0;
	for (u32 i = 0; i < extra.v[prec]; i++) out |= extra.v[prec + 1 + i] & (TPARAM_OWN | TPARAM_PLAIN);
	return out == TPARAM_OWN || out == TPARAM_PLAIN ? out : 0;
}
/* the #builtin fns that already have their other case declared */
static VecU32 case_pairs;

/* fi is one file; its declarations go to its module, mods.v[fi].unit, with the module's other files */
static void collect_module(u32 fi) {
	u32 mi = mods.v[fi].unit;
	cur_mod = mi;
	u32 root = mods.v[fi].root;
	for (u32 i = 0; i < NB(root); i++) {
		u32 n = extra.v[NA(root) + i];
		StrId name = decl_node_name(n);
		int kind = -1;
		switch (NK(n)) {
		case N_FN: kind = D_FN; break;
		case N_EXTERN: kind = D_EXTERN; break;
		case N_STRUCT: case N_ENUM: case N_ERROR: case N_ERRSET: kind = D_TYPE; break;
		case N_STATIC:
			if (NF(n) & F_DISCARD) {
				if (NF(n) & F_PUB) error_at(NT(n), "a discard has no name to publish: remove pub");
				node_ref[n] = new_decl(D_STATIC, mi, S_blank, n, NT(n));
				continue;
			}
			kind = D_STATIC; break;
		case N_IMPORT: kind = D_IMPORT; break;
		case N_USE: vpush(pending_uses, n); continue;
		}
		if (kind < 0) continue;
		if (kind == D_IMPORT) {
			u32 target = u32map_get(&import_targets, n);   /* the driver resolved the module */
			if (is_prelude_mod(target)) {
				error_at(NT(n), "%s is the prelude, in every program: write %s::name with no import", str_of(NA(n)), str_of(mods.v[target].std_name));
				continue;
			}
			StrId alias = NB(n) != NONE ? NB(n) : mods.v[target].name;
			if (alias == S_blank) {
				error_at(NT(n), "an import needs a name: delete it if nothing names it; pomar check dir checks every module in the folder");
				continue;
			}
			u32 prev = module_lookup(mi, alias);
			/* another file of the module imports it too: imports are the module's */
			if (prev != NONE && decls.v[prev].kind == D_IMPORT && decls.v[prev].aux == target && toks.v[decls.v[prev].tok].mod != fi) continue;
			u32 d = new_decl(D_IMPORT, mi, alias, n, NT(n));
			decls.v[d].aux = target;
			if (prev != NONE) {
				error_at(NT(n), "%s already declared%s%s", str_of(alias), other_file(prev, NT(n)),
					NB(n) == NONE ? ": import it under another name with as" : "");
				decls.v[d].aux2 |= IMPORT_CLASH;
			}
			mtab_put(mi, alias, d);
			continue;
		}
		StrId key = name;
		u32 prev = module_lookup(mi, key);
		int shared = 0;
		if (UNLIKELY(prev != NONE) && kind == D_FN && decls.v[prev].kind == D_FN && key == name && name != S_main) {
			/* a second function of this name: fine when both name their first parameter's type, and the types differ */
			StrId mine = fn_shared_type(n), theirs = fn_shared_type(decls.v[prev].node);
			if (mine != NONE && theirs != NONE) {
				if (!decls.v[prev].shared) { decls.v[prev].shared = 1; mtab_put(mi, op_key(name, theirs), prev); }
				key = op_key(name, mine);
				u32 same = module_lookup(mi, key);
				if (same != NONE) {
					error_at(NT(n), "%s already declared for %s%s: functions share a name when their first parameters are of different types",
						str_of(name), str_of(mine), other_file(same, NT(n)));
					continue;
				}
				shared = 1; prev = NONE;
			}
		}
		/* a #builtin fn declared twice, once for [plain T] and once for [own T], is one function with two cases:
		   the name finds the first, and the compiler picks the case by the argument */
		int second_case = 0;
		if (UNLIKELY(prev != NONE) && kind == D_FN && decls.v[prev].kind == D_FN && decls.v[prev].mod == mi) {
			u32 mine = builtin_case(n), theirs = builtin_case(decls.v[prev].node);
			int taken = 0;
			for (u32 k = 0; k < case_pairs.n; k++) if (case_pairs.v[k] == prev) taken = 1;
			if (mine && theirs && mine != theirs && !taken) { vpush(case_pairs, prev); second_case = 1; prev = NONE; }
		}
		if (prev != NONE) {
			int both_fn = kind == D_FN && decls.v[prev].kind == D_FN;
			int plain_import = decls.v[prev].kind == D_IMPORT && NB(decls.v[prev].node) == NONE;
			if (NK(n) == N_FN && NB(n) && NB(n) == NT(n)) {
				error_at(NT(n), "fn %s already declared%s: a type has one constructor; another way to make one is a named function, fn %s.name(...)",
					str_of(TOKSTR(NT(n))), other_file(prev, NT(n)), str_of(TOKSTR(NT(n))));
				continue;
			}
			error_at(NT(n), "%s already declared%s%s", str_of(name), other_file(prev, NT(n)),
				both_fn ? ": functions share a name only when the first parameter of each is of a named type, a different one each" :
				plain_import ? ": it names an import, give the import another name with as" : "");
			if (decls.v[prev].kind == D_IMPORT) decls.v[prev].aux2 |= IMPORT_CLASH;
			continue;
		}
		int sk = std_kind(mi);
		int is_bstruct = NK(n) == N_STRUCT && NX(n);
		int is_bfn = NK(n) == N_FN && NX(n) == FN_BUILTIN;
		if ((is_bstruct || is_bfn) && sk == SK_NONE) { error_at(NT(n), "#builtin is only for std/"); continue; }
		/* a std struct named like a builtin type must be that builtin type's declaration */
		int own_name = is_bstruct && ((sk == SK_STR && name == S_Str) || (sk == SK_STRING && name == S_String) ||
			(sk == SK_CORE && name == S_NoCopy) ||
			(sk == SK_ARRAY && (name == S_Array || name == S_Slice)) || (sk == SK_MAP && name == S_Map));
		if (kind == D_TYPE && is_builtin_type_name(name) && !own_name) error_at(NT(n), "%s is a builtin type", str_of(name));
		u32 d = new_decl(kind, mi, name, n, NT(n));
		decls.v[d].shared = (u8)shared;
		if (kind == D_FN && NX(n) == FN_DECL) decls.v[d].aux2 = NONE;
		if (NF(n) & F_PUB) decls.v[d].flags |= DF_PUB;
		else if (kind == D_FN && NX(n) == FN_IMPL) decls.v[d].flags |= DF_PRIVOP;
		if (kind == D_STATIC && (NF(n) & F_MUT)) decls.v[d].flags |= DF_MUT;
		if (kind == D_STATIC && !(NF(n) & F_MUT)) decls.v[d].flags |= DF_RO;
		if (!second_case) mtab_put(mi, key, d);
		node_ref[n] = d;
		if (is_bfn) bind_builtin_fn(d, n, sk);
		u32 grec, gft;
		if (is_bstruct) {
			/* the declaration is THE type: the compiler's id or generic stands for it */
			bind_builtin_struct(d, n, sk);
			if (generic_params(n, &grec, &gft)) decls.v[d].flags |= DF_GENERIC;
			continue;
		}
		if ((kind == D_TYPE || kind == D_FN) && generic_params(n, &grec, &gft)) {
			/* generic: nothing to resolve until it is instantiated */
			decls.v[d].flags |= DF_GENERIC;
			continue;
		}
		if (kind == D_TYPE) {
			int tk = NK(n) == N_STRUCT || NK(n) == N_ERROR ? TY_STRUCT : NK(n) == N_ENUM ? TY_ENUM : TY_ERRSET;
			TypeId t = type_new(tk, name);
			types.v[t].decl = d;
			types.v[t].flags |= TF_UNFILLED;
			if (NF(n) & F_OWN) types.v[t].flags |= TF_DECLOWN;
			if (NF(n) & F_PACKED) types.v[t].flags |= TF_PACKED;
			if (NK(n) == N_ERROR) { types.v[t].flags |= TF_ERROR; types.v[t].tag = next_error_tag++; }
			decls.v[d].type = t;
		}
	}
}

/* ---- type declarations: fields, variants, error sets ---- */

static void resolve_errset(u32 d);

static void flatten_errset(TypeId member, u32 tok, VecU32 *out, int reject_duplicates) {
	if (TK(member) == TY_ERRSET) {
		if (types.v[member].flags & TF_BUSY) { error_at(tok, "error set %s contains itself", type_str(member)); return; }
		if (types.v[member].decl != NONE && !types.v[member].count) resolve_errset(types.v[member].decl);
		Type *m = &types.v[member];
		for (u32 i = 0; i < m->count; i++) flatten_errset(tfields.v[m->fields + i].type, tok, out, reject_duplicates);
		return;
	}
	if (!type_is_error(member)) { if (member != TYPE_BAD) error_at(tok, "%s is not an error", type_str(member)); return; }
	for (u32 i = 0; i < out->n; i++) if (out->v[i] == member) {
		if (reject_duplicates) error_at(tok, "duplicate error %s in inline error set", type_str(member));
		return;
	}
	vpush(*out, member);
}

static void set_errset_members(TypeId t, VecU32 *members, u32 tok) {
	types.v[t].fields = tfields.n; types.v[t].count = members->n;
	types.v[t].flags &= ~TF_UNFILLED;
	for (u32 i = 0; i < members->n; i++) {
		TypeId member = members->v[i];
		TField field = {types.v[member].name, member, 0, tok, 0};
		vpush(tfields, field);
	}
}

static void resolve_type_decl(u32 d) {
	cur_mod = decls.v[d].mod;
	fill_type(d, decls.v[d].type);
}

/* the fields or variants of declaration d, into type t (the declared type, or an instance) */
static void fill_type(u32 d, TypeId t) {
	u32 n = decls.v[d].node;
	u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	if (t == TYPE_STR || t == TYPE_STRING || t == TYPE_NOCOPY) {
		/* a #builtin struct has no fields in source: types_init seeded the private ones the runtime lays out */
		cur_mod = save_mod;
		return;
	}
	switch (NK(n)) {
	case N_STRUCT: fill_fields(t, NA(n), NB(n), 1); break;
	case N_ERROR: fill_fields(t, NA(n), NB(n), 0); break;
	case N_ENUM: {
		types.v[t].fields = tfields.n; types.v[t].count = NB(n);
		for (u32 i = 0; i < NB(n); i++) {
			u32 v = extra.v[NA(n) + i];
			for (u32 j = 0; j < i; j++) if (tfields.v[types.v[t].fields + j].name == TOKSTR(NT(v)))
				error_at(NT(v), "variant %s declared twice", str_of(TOKSTR(NT(v))));
			TField tf = {TOKSTR(NT(v)), TYPE_BAD, 0, NT(v), 0}; vpush(tfields, tf);
		}
		for (u32 i = 0; i < NB(n); i++) {
			u32 v = extra.v[NA(n) + i];
			TypeId vt = type_new(TY_STRUCT, TOKSTR(NT(v)));
			types.v[vt].flags |= TF_VARIANT | TF_UNFILLED;
			types.v[vt].a = t; types.v[vt].b = i; types.v[vt].decl = d;
			if (NF(v) & F_HASFIELDS) fill_fields(vt, NB(v), NX(v), 0);
			else if (NA(v) != NONE) {
				types.v[vt].fields = tfields.n; types.v[vt].count = 1;
				TField tf = {S_value, TYPE_BAD, 0, NT(v), 0}; vpush(tfields, tf);
				TypeId pty = resolve_type(NA(v));   /* may grow tfields: store after */
				tfields.v[types.v[vt].fields].type = pty;
			}
			types.v[vt].flags &= ~TF_UNFILLED;
			tfields.v[types.v[t].fields + i].type = vt;
		}
		break;
	}
	case N_ERRSET: resolve_errset(d); break;
	}
	if (NK(n) != N_ERRSET) types.v[t].flags &= ~TF_UNFILLED;   /* an error set clears it with its members */
	cur_mod = save_mod;
}

static void resolve_errset(u32 d) {
	u32 n = decls.v[d].node;
	TypeId t = decls.v[d].type;
	if (types.v[t].count || (types.v[t].flags & TF_BUSY)) return;
	types.v[t].flags |= TF_BUSY;
	VecU32 members = {0};
	u32 save = cur_mod; cur_mod = decls.v[d].mod;
	for (u32 i = 0; i < NB(n); i++) {
		u32 tn = extra.v[NA(n) + i];
		TypeId m = resolve_type_name(tn, 0);
		flatten_errset(m, NT(tn), &members, 0);
	}
	cur_mod = save;
	types.v[t].flags &= ~TF_BUSY;
	set_errset_members(t, &members, NT(n));
	free(members.v);
}

/* Anonymous sets are structural: the same concrete errors in any order have one type id. */
static TypeId inline_errset(VecU32 *members, u32 tok) {
	for (TypeId t = TYPE_FIXED_COUNT; t < types.n; t++) {
		if (TK(t) != TY_ERRSET || types.v[t].decl != NONE || types.v[t].count != members->n) continue;
		u32 i = 0;
		while (i < members->n && errset_contains(t, members->v[i])) i++;
		if (i == members->n) return t;
	}
	TypeId t = type_new(TY_ERRSET, NONE);
	set_errset_members(t, members, tok);
	return t;
}

/* E1 | E2 is an error set. With a value first, T | E1 | E2 is a result over that set. */
static TypeId resolve_union(u32 n) {
	TypeId first = not_bit(resolve_type(NA(n)), NT(n));
	u32 rhs = NB(n);
	int errors_only = type_is_error(first), list = NK(rhs) == N_TY_ERRSET;
	u32 count = list ? NB(rhs) : 1;
	VecU32 members = {0};
	if (errors_only) flatten_errset(first, NT(n), &members, 1);
	TypeId error = TYPE_BAD;
	int valid = 1;
	for (u32 i = 0; i < count; i++) {
		u32 tn = list ? extra.v[NA(rhs) + i] : rhs;
		error = resolve_type(tn);
		if (type_is_error(error)) {
			if (errors_only || list) flatten_errset(error, NT(tn), &members, 1);
		} else if (!errors_only && !list && TK(error) == TY_TPARAM) {
			/* a generic signature's pattern: the instance checks that the bound argument is an error */
		} else {
			valid = 0;
			if (error == TYPE_BAD) continue;
			if (errors_only && !list)
				error_at(NT(tn), "the value goes before the error: write %s | %s", type_str(error), type_str(first));
			else if (TK(error) == TY_ENUM && types.v[error].decl != NONE) enum_as_error(NT(tn), error);
			else error_at(NT(tn), "%s is not an error; use an enum for general unions", type_str(error));
		}
	}
	if (!valid) error = TYPE_BAD;
	else if (errors_only || list) error = inline_errset(&members, NT(n));
	free(members.v);
	if (errors_only) return error;
	return type_result(first, error);
}

/* ---- signatures, and the instances of generic functions ---- */

static void sig_from(u32 d, u32 ps, u32 np, u32 ret, int is_extern) {
	Sig s = {0};
	s.pstart = sparams.n; s.np = np; s.node = decls.v[d].node; s.decl = d; s.is_extern = (u8)is_extern;
	s.is_alloc = (NF(decls.v[d].node) & F_ALLOCFN) != 0;
	s.is_unsafe = NK(decls.v[d].node) == N_FN && (NF(decls.v[d].node) & F_UNSAFEFN) != 0;
	s.is_export = NK(s.node) == N_FN && (NF(s.node) & F_EXPORTFN) != 0;
	s.local_first = s.local_end = NONE; s.link = NONE;
	for (u32 i = 0; i < np; i++) {
		u32 p = extra.v[ps + i];
		SigParam sp = {TOKSTR(NT(p)), TYPE_BAD, (NF(p) & F_OWN) ? 1 : 0, NB(p), NT(p), NONE, 0};
		sp.mut = (NF(p) & F_MUT) ? 1 : 0;
		for (u32 j = 0; j < i; j++) if (sparams.v[s.pstart + j].name == sp.name && sp.name != S_blank) error_at(NT(p), "parameter %s declared twice", str_of(sp.name));
		vpush(sparams, sp);
	}
	for (u32 i = 0; i < np; i++) {
		saw_tparam = 0;
		TypeId pt = resolve_type(NA(extra.v[ps + i]));
		sparams.v[s.pstart + i].type = pt;
		SigParam *sp = &sparams.v[s.pstart + i];
		const char *nm = str_of(sp->name);
		if (TK(pt) == TY_BLOCK || TK(pt) == TY_TEXT) {
			s.is_inline = 1;
			if (s.is_export) error_at(sp->tok, "an #export function cannot take a #block or #text");
			if (is_extern) error_at(sp->tok, "an extern cannot take a #block");
			else if (TK(pt) == TY_BLOCK && i != np - 1)
				error_at(sp->tok, "%s is a #block and must be the last parameter: a function takes one block, after the others", nm);
		}
		if ((sp->own || sp->mut) && (TK(pt) == TY_PTR || TK(pt) == TY_BLOCK))
			error_at(sp->tok, "%s cannot be %s: a %s parameter only borrows", nm, sp->own ? "own" : "mut", TK(pt) == TY_PTR ? "pointer" : "#block");
		else if (sp->own)   /* the mode follows the type: an own type is consumed, and mut x: T is a writable copy */
			error_at(sp->tok, "own is on the type: write %s: %s", nm, type_str(pt));
		else if (sp->mut && type_is_own(pt) && !saw_tparam)
			error_at(sp->tok, "%s is own and writable already: write %s: %s", type_str_bare(pt), nm, type_str(pt));
		sp->own = 0;
	}
	s.ret = ret == NONE ? TYPE_NOTHING : resolve_type(ret);
	if (TK(s.ret) == TY_TEXT) error_at(NT(ret), "#text cannot be returned; return Str or String with an explicit allocator");
	vpush(sigs, s);
	decls.v[d].aux = sigs.n - 1;
	if (s.is_inline) decls.v[d].flags |= DF_INLINE;
}


/* a generic function for these type arguments: its declaration parsed again into fresh
   nodes, its signature resolved with the parameters bound; the body is checked later */
/* lazy std: a function of a std module is checked only once something checked refers to it. fn_used[d] is that
   reference, set wherever the checker resolves a function: a call, a function value, a core::fmt a print reaches,
   an op::cmp a sort reaches. fn_checked[d] says its body was checked. Off for test builds and the library.
   A global or a type gets the mark where it is named too, for lint_unused_decls. */
static u8 *fn_used, *fn_checked; static u32 fn_used_n;
static inline void mark_fn_used(u32 d) { if (d < fn_used_n) fn_used[d] = 1; }
/* the &m x and m x of a fresh instance body, nodes lo..hi, take what their mutability parameters are bound to:
   &mut x and mut x when mut; &x and a bare x when ro, the mark node becoming its operand */
static void bind_marks(u32 lo, u32 hi, u32 prec, const TypeId *args) {
	if (prec == NONE) return;
	for (u32 n = lo; n <= hi; n++) {
		int k = NK(n);
		if ((k != N_ADDR && k != N_MARK) || NB(n) == 0) continue;
		StrId name = NB(n) - 1; TypeId v = NONE;
		for (u32 i = 0; i < extra.v[prec]; i++) if (tparam_name(prec, i) == name) v = args[i];
		nodes.v[n].b = 0;
		if (v == TYPE_BITMUT) { if (k == N_ADDR) nodes.v[n].flags |= F_MUT; }
		else if (k == N_MARK) nodes.v[n] = nodes.v[NA(n)];
	}
}

static u32 instantiate_fn(u32 d, const TypeId *args, u32 n, u32 tok) {
	Inst *have = inst_find(&fn_insts, &fn_ix, d, args, n);
	if (have) return have->result;
	if (fn_insts.n > 20000) { error_at(tok, "too many instances of generic functions: one that calls itself with growing type arguments?"); return NONE; }
	u32 ft = NONE, prec = decl_tparams(d, &ft);
	u32 first = nodes.n;
	u32 node = reparse_decl(ft);
	bind_marks(first, node, prec, args);
	sema_tables_grow();
	u32 d2 = new_decl(D_FN, decls.v[d].mod, decls.v[d].name, node, NT(node));
	decls.v[d2].flags = (decls.v[d].flags & DF_PUB) | DF_INSTANCE;
	decls.v[d2].hook = decls.v[d].hook;
	node_ref[node] = d2;
	push_span(d2, first, node + 1);
	Inst in; memset(&in, 0, sizeof in);
	in.decl = d; in.n = n; in.result = d2; in.tok = tok;
	in.site = err_site != NONE && tok != NONE && mods.v[toks.v[tok].mod].is_std ? err_site : tok;
	in.user_mod = inst_mod != NONE ? inst_mod : in.site != NONE ? mods.v[toks.v[in.site].mod].unit : NONE;
	for (u32 k = 0; k < n && k < 16; k++) in.args[k] = args[k];
	vpush(fn_insts, in);
	inst_index_put(&fn_ix, fn_insts.v, fn_insts.n - 1, inst_key_hash(&in), inst_key_hash);
	inst_index_put(&fn_by_result, fn_insts.v, fn_insts.n - 1, inst_result_hash(&in), inst_result_hash);
	TEnv save = tenv; u32 save_mod = cur_mod, save_inst_mod = inst_mod; TypeId save_hint = generic_hint;
	cur_mod = decls.v[d].mod; generic_hint = NONE;
	inst_mod = in.user_mod;
	tenv_set(prec, args);
	u32 rec = NA(node);
	u32 save_ctx = inst_ctx; int save_ctx_type = inst_ctx_type;
	inst_ctx = fn_insts.n - 1; inst_ctx_type = 0;   /* a bad type in the signature says which instance */
	sig_from(d2, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 0);
	inst_ctx = save_ctx; inst_ctx_type = save_ctx_type;
	tenv = save; cur_mod = save_mod; inst_mod = save_inst_mod; generic_hint = save_hint;
	vpush(pending_insts, d2);
	return d2;
}

static const char *inst_name(u32 d, const TypeId *args, u32 n) {
	static __thread char b[512];
	size_t l = 0;
	/* the last bytes are kept for the ] */
	buf_addf(b, sizeof b - 1, &l, "%s[", str_of(decls.v[d].name));
	for (u32 i = 0; i < n; i++) buf_addf(b, sizeof b - 1, &l, "%s%s", i ? ", " : "", type_str(args[i]));
	buf_addf(b, sizeof b, &l, "]");
	return b;
}

/* after an error inside an instance: which one, and where it was made */
static void inst_error_note(void) {
	if (inst_ctx == NONE) return;
	Inst *c = inst_ctx_type ? &type_insts.v[inst_ctx] : &fn_insts.v[inst_ctx];
	const char *nm = inst_ctx_type ? type_str(c->result) : inst_name(c->decl, c->args, c->n);
	if (err_moved_from != NONE) note_at(err_moved_from, "in %s, here", nm);
	else note_at(c->tok, "in %s, instantiated here", nm);
}

/* ---- what may cross to C ---- */

/* ffi: what crosses to C. Numbers, bool and pointers, and by value a plain struct whose every
   field crosses on its own (a [N]T field too, when T does). The layout needs no conversion:
   declaration order and natural alignment are C's. On failure `path` names the way down to the
   offender ("Body.name", "Body.m[]"), `bad` is its type and `why` what is wrong with it. */
/* the *#unsafe fn types ffi_walk is inside: struct V { f: *#unsafe fn(V) } leads back to one */
static TypeId ffi_fn_active[64];
static u32 ffi_fn_depth;
static int ffi_walk(TypeId t, char *path, size_t cap, TypeId *bad, const char **why);
static int ffi_walk_fn(TypeId t, char *path, size_t cap, TypeId *bad, const char **why) {
	Type *ty = &types.v[t];
	for (u32 i = 0; i < ffi_fn_depth; i++) if (ffi_fn_active[i] == t) return 1;   /* checked further up */
	if (ffi_fn_depth == 64) return 1;
	ffi_fn_active[ffi_fn_depth++] = t;
	int ok = 1;
	for (u32 i = 0; ok && i < ty->count; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		if (f.offset == 1) { *bad = f.type; *why = "can't cross to C, own parameter"; ok = 0; }
		else if (TK(f.type) == TY_FIXED) { *bad = f.type; *why = "can't cross to C by value, put it in a struct"; ok = 0; }
		else ok = ffi_walk(f.type, path, cap, bad, why);
	}
	TypeId r = types.v[t].b;
	if (ok && TK(r) == TY_FIXED) { *bad = r; *why = "can't cross to C by value, put it in a struct"; ok = 0; }
	else if (ok) ok = r == TYPE_NOTHING || r == TYPE_NEVER || ffi_walk(r, path, cap, bad, why);
	ffi_fn_depth--;
	return ok;
}
static int ffi_walk(TypeId t, char *path, size_t cap, TypeId *bad, const char **why) {
	if (type_opt_niche(t)) t = types.v[t].a;   /* ?*T and ?*#unsafe fn are C's pointer, NULL their none */
	Type *ty = &types.v[t];
	if (type_is_num(t) || ty->kind == TY_BOOL || ty->kind == TY_NOTHING) return 1;
	if (ty->kind == TY_PTR) {
		TypeId pt = type_opt_niche(ty->a) ? types.v[ty->a].a : ty->a;
		if (TK(pt) == TY_FNPTR) return ffi_walk(pt, path, cap, bad, why);   /* C writes or reads a function pointer there */
		Type *p = &types.v[ty->a];
		if (type_is_num(ty->a) || p->kind == TY_BOOL || p->kind == TY_PTR || type_opt_niche(ty->a) || (p->kind == TY_STRUCT && !(p->flags & (TF_OWN))) ||
				p->kind == TY_NOTHING) return 1;
		*bad = t; *why = "can't cross to C"; return 0;
	}
	if (ty->kind == TY_FNPTR) {
		/* C calls it, or hands it over to be called: only a *#unsafe fn says the checker does not vouch for it */
		if (!(ty->flags & TF_UNSAFE)) { *bad = t; *why = "can't cross to C, use *#unsafe fn(...)"; return 0; }
		return ffi_walk_fn(t, path, cap, bad, why);
	}
	size_t l = strlen(path);
	if (ty->kind == TY_FIXED) {
		snprintf(path + l, cap - l, "[]");
		if (!ffi_walk(ty->a, path, cap, bad, why)) return 0;
		path[l] = 0;
		return 1;
	}
	*bad = t;
	if (ty->kind != TY_STRUCT) { *why = "can't cross to C"; return 0; }
	type_layout(t, NONE);
	ty = &types.v[t];
	if (ty->flags & TF_OWN) { *why = "can't cross to C, it is an own type"; return 0; }
	if (ty->flags & TF_NOCOPY) { *why = "can't cross to C, it cannot be copied"; return 0; }
	if (ty->flags & TF_PACKED) { *why = "can't cross to C, #packed does not match C's layout"; return 0; }
	if (!ty->size) { *why = "can't cross to C, it is empty"; return 0; }
	for (u32 i = 0; i < ty->count; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		snprintf(path + l, cap - l, ".%s", str_of(f.name));
		if (!ffi_walk(f.type, path, cap, bad, why)) return 0;
		path[l] = 0;
	}
	return 1;
}

/* an error for a parameter or result that does not cross, or 0 */
static int ffi_check(TypeId t, u32 tok) {
	char path[512];
	TypeId bad = NONE; const char *why = "";
	if (type_cycle) return 1;   /* the walk would not end, and the program has its error */
	snprintf(path, sizeof path, "%s", type_str(t));
	/* a [N]T alone has no C form: C passes arrays as pointers */
	if (TK(t) != TY_FIXED && ffi_walk(t, path, sizeof path, &bad, &why)) return 1;
	if (TK(t) == TY_FIXED) { error_at(tok, "%s can't cross to C by value, put it in a struct", type_str(t)); return 0; }
	if (bad == t && (TK(t) == TY_STRUCT || TK(t) == TY_FNPTR)) error_at(tok, "%s %s", type_str(t), why);
	else if (bad == t) error_at(tok, "%s cannot cross an extern boundary%s", type_str(t), t == TYPE_STR ? ", pass ptr and len" : "");
	else error_at(tok, "%s: %s %s", path, type_str(bad), why);
	return 0;
}

/* does a type that crosses hold a pointer anywhere: C's pointers are 4 bytes on wasm32, pomarlang's 8 */
int ffi_holds_ptr(TypeId t) {
	Type *ty = &types.v[t];
	if (ty->kind == TY_PTR || ty->kind == TY_FNPTR || type_opt_niche(t)) return 1;
	if (ty->kind == TY_FIXED) return ffi_holds_ptr(ty->a);
	if (ty->kind != TY_STRUCT) return 0;
	for (u32 i = 0; i < ty->count; i++) if (ffi_holds_ptr(tfields.v[types.v[t].fields + i].type)) return 1;
	return 0;
}

static int valid_c_ident(const char *s) {
	if (!s || !*s) return 0;
	if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_')) return 0;
	for (const char *p = s + 1; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) return 0;
	return 1;
}
static int reserved_export_name(const char *s) {
	return !strcmp(s, "main") || !strcmp(s, "pomar_main") || !strcmp(s, "pmr_entry")
	    || !strcmp(s, "pmr_init") || !strcmp(s, "pmr_start") || !strcmp(s, "pmr_trace_info");
}

/* Private mains are entry points when their modules run on their own. An imported pub main is an ordinary function. */
static int is_entry_main(const Decl *dd) {
	return dd->kind == D_FN && dd->name == S_main && (dd->mod == 0 || !(dd->flags & DF_PUB));
}

static void resolve_sigs(void) {
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		cur_mod = dd->mod;
		u32 n = dd->node;
		if (dd->kind == D_FN && (dd->flags & DF_BUILTIN)) continue;   /* the compiler's code: no body, no instances, no Sig */
		if (dd->kind == D_FN && (dd->flags & DF_GENERIC)) {
			/* instances get signatures; here only whether it is inline */
			u32 rec = NA(n);
			for (u32 i = 0; i < extra.v[rec + 1]; i++)
				if (NK(NA(extra.v[extra.v[rec] + i])) == N_TY_BLOCK || NK(NA(extra.v[extra.v[rec] + i])) == N_TY_TEXT)
					decls.v[d].flags |= DF_INLINE;
			continue;
		}
		if (dd->kind == D_FN) {
			u32 rec = NA(n);
			sig_from(d, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 0);
			Sig *s = &sigs.v[decls.v[d].aux];
			if (s->is_export && !is_entry_main(&decls.v[d])) {   /* check_mains diagnoses an exported entry point */
				s->link = extra.v[rec + 5];
				StrId ename = s->link != NONE ? s->link : decls.v[d].name;
				const char *es = str_of(ename);
				u32 tok = decls.v[d].tok;
				if (!valid_c_ident(es) || strlen(es) != str_len(ename))
					error_at(tok, "#export name \"%s\" must be a valid C identifier", es);
				else if (reserved_export_name(es))
					error_at(tok, "#export name \"%s\" is reserved by the runtime", es);
				for (u32 i = 0; i < s->np; i++) {
					SigParam sp = sparams.v[s->pstart + i];
					if (sp.type == TYPE_NOTHING) error_at(sp.tok, "Nothing cannot be a parameter of an #export function");
					else if (TK(sp.type) != TY_BLOCK && TK(sp.type) != TY_TEXT) ffi_check(sp.type, sp.tok);
				}
				ffi_check(s->ret, NT(n));
				vpush(export_decls, d);
			}
		} else if (dd->kind == D_EXTERN) {
			u32 rec = NA(n);
			sig_from(d, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 1);
			Sig *s = &sigs.v[decls.v[d].aux];
			s->link = extra.v[rec + 3];
			for (u32 i = 0; i < s->np; i++) ffi_check(sparams.v[s->pstart + i].type, sparams.v[s->pstart + i].tok);
			ffi_check(s->ret, NT(n));
		}
	}
	for (u32 i = 0; i < export_decls.n; i++) {
		u32 di = export_decls.v[i];
		Sig *si = &sigs.v[decls.v[di].aux];
		StrId ni = si->link != NONE ? si->link : decls.v[di].name;
		for (u32 j = 0; j < i; j++) {
			u32 dj = export_decls.v[j];
			Sig *sj = &sigs.v[decls.v[dj].aux];
			StrId nj = sj->link != NONE ? sj->link : decls.v[dj].name;
			if (ni == nj) {
				error_at(decls.v[di].tok, "duplicate #export symbol \"%s\"", str_of(ni));
				break;
			}
		}
	}
}
