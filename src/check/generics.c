/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Generics: type parameters resolve through an environment; generic types
 * and functions are instantiated per list of type arguments, each once.
 * ====================================================================== */
typedef struct { StrId names[16]; TypeId types[16]; u32 n; } TEnv;
static TEnv tenv;
static int saw_tparam;   /* set when resolving a type met a type parameter: mut x: T may turn out own, mut x: File cannot */
static TypeId generic_hint = NONE;   /* an instance a bare generic name may stand for */
static inline void mark_fn_used(u32 d);   /* decls.c */

/* binds the type parameters of record prec ([n, StrId...]) to args */
static void tenv_set(u32 prec, const TypeId *args) {
	tenv.n = extra.v[prec] > 16 ? 16 : extra.v[prec];
	for (u32 i = 0; i < tenv.n; i++) { tenv.names[i] = extra.v[prec + 1 + i] & TPARAM_NAME; tenv.types[i] = args[i]; }
}
static u32 decl_tparams(u32 d, u32 *first_tok) {
	u32 rec, ft;
	if (!generic_params(decls.v[d].node, &rec, &ft)) return NONE;
	if (first_tok) *first_tok = ft;
	return rec;
}
/* parameter i of record prec: its name, and whether it is a mutability parameter ([T, m]: m is) */
static StrId tparam_name(u32 prec, u32 i) { return extra.v[prec + 1 + i] & TPARAM_NAME; }
static int tparam_is_bit(u32 prec, u32 i) { return (extra.v[prec + 1 + i] & TPARAM_MUT) != 0; }
/* what mutability parameter name is bound to here: mut, ro, or a placeholder while inferring; NONE after an error */
static TypeId tenv_bit(StrId name, u32 tok) {
	for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == name) return tenv.types[k];
	error_at(tok, "unknown mutability parameter %s", str_of(name));
	return NONE;
}
/* what a bound mutability argument says for a Slice's b: 0 read-only, 1 writable, 2 + k for a placeholder while inferring */
static u32 bit_of(TypeId v) { return TK(v) == TY_BIT ? types.v[v].a : TK(v) == TY_TPARAM ? 2 + types.v[v].a : 0; }
/* a mutability argument, mut or ro, written where a type goes */
static TypeId not_bit(TypeId t, u32 tok) {
	if (TK(t) == TY_BIT) { error_at(tok, "%s is a mutability argument, not a type", type_str(t)); return TYPE_BAD; }
	return t;
}
enum { TC_SLICE, TC_MAP_KEY, TC_ARRAY, TC_MAP_VAL, TC_CHANNEL, TC_PLAIN_ARG, TC_OWN_ARG };
/* how many type fills are open: the declarations at the start, or a generic instance's fields. While any is,
   no type is laid out, and the checks that need a layout wait for fill_checks_drain */
static int filling_types;
static void check_type_rule(TypeId t, u32 tok, int kind, u32 decl, StrId param);
static int fill_checks_pending(void);
static void fill_checks_drain(void);

/* the written arguments of generic d: a mutability parameter takes mut or ro, a type parameter a type */
static int targs_kinds_ok(u32 d, const TypeId *args, u32 n, u32 tok) {
	u32 prec = decl_tparams(d, NULL);
	if (prec == NONE) return 1;
	for (u32 i = 0; i < n && i < extra.v[prec]; i++) {
		if (TK(args[i]) == TY_TPARAM) continue;   /* a placeholder while inferring: either kind */
		int bit = tparam_is_bit(prec, i), got = TK(args[i]) == TY_BIT;
		if (bit && !got && TK(args[i]) != TY_BAD) {
			error_at(tok, "%s is a mutability parameter of %s: write mut or ro, not %s",
				str_of(tparam_name(prec, i)), str_of(decls.v[d].name), type_str(args[i]));
			return 0;
		}
		u32 constraint = extra.v[prec + 1 + i] & (TPARAM_PLAIN | TPARAM_OWN);
		if (constraint && !got && TK(args[i]) != TY_BAD) {
			int ck = constraint == TPARAM_OWN ? TC_OWN_ARG : TC_PLAIN_ARG;
			if (filling_types) check_type_rule(args[i], tok, ck, d, tparam_name(prec, i));
			else {
				int eb = n_errors;
				check_type_rule(args[i], tok, ck, d, tparam_name(prec, i));
				if (n_errors != eb) return 0;
			}
		}
		if (!bit && got) {
			error_at(tok, "%s is a type parameter of %s: %s is a mutability, not a type",
				str_of(tparam_name(prec, i)), str_of(decls.v[d].name), type_str(args[i]));
			return 0;
		}
	}
	return 1;
}

/* site: the user code this instance serves, through std instances; user_mod: the module of the code outside
   any instance that started the chain, whose private operators the instance sees (inst_mod while it is checked) */
typedef struct { u32 decl; u32 n; TypeId args[16]; u32 result; u32 tok; u32 site; u32 user_mod; } Inst;
static VEC(Inst) type_insts;
/* #typeid: typeid_num[t] is 1 + the number given to type t, 0 for none yet; numbers count from 0 in order of first use */
static u32 *typeid_num; static u32 typeid_cap, typeid_n;
static u32 typeid_of(TypeId t) {
	if (t >= typeid_cap) {
		u32 old = typeid_cap, cap = types.n + 1024;
		typeid_num = xrealloc(typeid_num, cap * sizeof *typeid_num);
		for (u32 i = old; i < cap; i++) typeid_num[i] = 0;
		typeid_cap = cap;
	}
	if (!typeid_num[t]) typeid_num[t] = ++typeid_n;
	return typeid_num[t] - 1;
}
static VEC(Inst) fn_insts;
static VecU32 pending_insts;
static u32 inst_ctx = NONE;   /* index of the instance being checked, for error notes (an index: the vectors grow meanwhile) */
static u32 inst_mod = NONE;   /* the module whose code made the instance being checked: its private operators serve it */
static int inst_ctx_type;     /* inst_ctx is in type_insts, not fn_insts: a generic struct's fields are being resolved */

/* a hash index over a VEC(Inst), open addressing, each slot an index + 1: by the instance's key (decl, args) in
   type_ix and fn_ix, and by the declaration an instance made (its result) in fn_by_result */
typedef struct { u32 *slot; u32 cap, n; } InstIndex;
static InstIndex type_ix, fn_ix, fn_by_result;
static u32 inst_hash(u32 d, const TypeId *args, u32 n) {
	u32 h = d * 2654435761u;
	for (u32 k = 0; k < n; k++) h = (h ^ args[k]) * 16777619u;
	return h ^ (h >> 15);
}
static void inst_index_clear(InstIndex *ix) { if (ix->cap) memset(ix->slot, 0, ix->cap * sizeof *ix->slot); ix->n = 0; }
/* enters instance i of v under hash h, growing the table past half full: hash_of gives an older entry's hash again */
static void inst_index_put(InstIndex *ix, const Inst *v, u32 i, u32 h, u32 (*hash_of)(const Inst *)) {
	if ((ix->n + 1) * 2 > ix->cap) {
		u32 nc = ix->cap ? ix->cap * 2 : 256, *ns = xrealloc(NULL, nc * sizeof *ns);
		memset(ns, 0, nc * sizeof *ns);
		for (u32 k = 0; k < ix->cap; k++) if (ix->slot[k]) {
			u32 at = hash_of(&v[ix->slot[k] - 1]) & (nc - 1);
			while (ns[at]) at = (at + 1) & (nc - 1);
			ns[at] = ix->slot[k];
		}
		free(ix->slot); ix->slot = ns; ix->cap = nc;
	}
	u32 at = h & (ix->cap - 1);
	while (ix->slot[at]) at = (at + 1) & (ix->cap - 1);
	ix->slot[at] = i + 1; ix->n++;
}
static u32 inst_key_hash(const Inst *x) { return inst_hash(x->decl, x->args, x->n); }
static u32 inst_result_hash(const Inst *x) { return x->result * 2654435761u; }

static Inst *inst_find(void *vv, InstIndex *ix, u32 d, const TypeId *args, u32 n) {
	VEC(Inst) *v = vv;
	if (!ix->cap) return NULL;
	for (u32 at = inst_hash(d, args, n) & (ix->cap - 1); ix->slot[at]; at = (at + 1) & (ix->cap - 1)) {
		Inst *x = &v->v[ix->slot[at] - 1];
		if (x->decl != d || x->n != n) continue;
		int same = 1;
		for (u32 k = 0; k < n && same; k++) same = x->args[k] == args[k];
		if (same) return x;
	}
	return NULL;
}
/* the function instance whose declaration is d2, NULL for none (a generated JSON conversion is no instance) */
static Inst *fn_inst_of(u32 d2) {
	if (!fn_by_result.cap) return NULL;
	for (u32 at = (d2 * 2654435761u) & (fn_by_result.cap - 1); fn_by_result.slot[at]; at = (at + 1) & (fn_by_result.cap - 1))
		if (fn_insts.v[fn_by_result.slot[at] - 1].result == d2) return &fn_insts.v[fn_by_result.slot[at] - 1];
	return NULL;
}

static void fill_type(u32 d, TypeId t);

static TypeId instantiate_type(u32 d, const TypeId *args, u32 n, u32 tok) {
	for (u32 i = 0; i < n; i++) if (TK(args[i]) == TY_TEXT) {
		error_at(tok, "#text cannot be stored in a container or generic value"); return TYPE_BAD;
	}
	if (d == array_decl || d == slice_decl || d == map_decl || d == thread_decl || d == channel_decl) {
		if (d == array_decl) check_type_rule(args[0], tok, TC_ARRAY, NONE, NONE);
		else if (d == slice_decl) check_type_rule(args[0], tok, TC_SLICE, NONE, NONE);
		else if (d == map_decl) { check_type_rule(args[0], tok, TC_MAP_KEY, NONE, NONE); check_type_rule(args[1], tok, TC_MAP_VAL, NONE, NONE); }
		else if (d == channel_decl) check_type_rule(args[0], tok, TC_CHANNEL, NONE, NONE);
		/* Array[T], Map[K, V], Thread[R] and Channel[T] are the builtin types: never instantiated, the declaration is only theirs */
		TypeId bt = d == array_decl ? type_array(args[0])
			: d == slice_decl ? type_slice(args[0], n > 1 ? bit_of(args[1]) : 0) : d == map_decl ? type_map(args[0], args[1])
			: d == thread_decl ? type_thread(args[0]) : type_channel(args[0]);
		type_seed_fields(bt);
		return bt;
	}
	Inst *have = inst_find(&type_insts, &type_ix, d, args, n);
	if (have) return have->result;
	if (type_insts.n > 20000) {
		error_at(tok, "too many instances of generic types: a type that instantiates itself with growing arguments?");
		return TYPE_BAD;
	}
	u32 node = decls.v[d].node;
	int tk = NK(node) == N_ENUM ? TY_ENUM : TY_STRUCT;
	TypeId t = type_new(tk, decls.v[d].name);
	types.v[t].decl = d;
	if (NF(node) & F_OWN) types.v[t].flags |= TF_DECLOWN;
	if (NF(node) & F_PACKED) types.v[t].flags |= TF_PACKED;
	types.v[t].targs = extra.n;
	vpush(extra, n);
	for (u32 k = 0; k < n; k++) vpush(extra, args[k]);
	Inst in; memset(&in, 0, sizeof in);
	in.decl = d; in.n = n; in.result = t; in.tok = tok;
	for (u32 k = 0; k < n && k < 16; k++) in.args[k] = args[k];
	vpush(type_insts, in);   /* before the fields: a field may name this same instance */
	inst_index_put(&type_ix, type_insts.v, type_insts.n - 1, inst_key_hash(&in), inst_key_hash);
	TEnv save = tenv; TypeId save_hint = generic_hint;
	u32 save_ctx = inst_ctx; int save_ctx_type = inst_ctx_type;
	tenv_set(decl_tparams(d, NULL), args);
	generic_hint = NONE;
	inst_ctx = type_insts.n - 1; inst_ctx_type = 1;   /* a bad field type says which instance */
	types.v[t].flags |= TF_UNFILLED;
	filling_types++;
	fill_type(d, t);
	inst_ctx = save_ctx; inst_ctx_type = save_ctx_type;
	tenv = save; generic_hint = save_hint;
	/* the outermost fill: every type it named is complete now */
	if (--filling_types == 0 && fill_checks_pending()) {
		type_layout(t, tok);
		fill_checks_drain();
	}
	return t;
}

/* ---- type names: a written path to a type, or to an enum's variant ---- */

/* Camel path, maybe qualified: a type, or a variant of an enum. */
static TypeId resolve_type_name(u32 n, int allow_variant);
/* The prelude's public types can be used without a module qualifier. */
u32 prelude_type_decl(StrId name) {
	u32 pre[] = {prelude_string_mod, prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod};
	for (u32 i = 0; i < sizeof pre / sizeof *pre; i++) {
		if (pre[i] >= mods.n) continue;
		u32 d = module_lookup(pre[i], name);
		if (d != NONE && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_PUB)) return d;
	}
	return NONE;
}
/* a type name module mod lacks: a use's, else an error. A use's makes the node qualified, as if written so */
static COLD TypeId type_name_missing(u32 n, int allow_variant, u32 mod) {
	StrId first = extra.v[NB(n) + 1];
	u32 tok = NT(n);
	u32 d;
	/* other languages' Result[T, E]: no type of that name here unless the program declares one */
	if (NA(n) == NONE && first == S_Result && extra.v[NB(n) + 1 + extra.v[NB(n)]] == 2) {
		error_at(tok, "a value or an error is written T | E");
		return TYPE_BAD;
	}
	if (NA(n) == NONE && parsed_use && (d = use_lookup(cur_mod, first, tok)) != NONE && decls.v[d].kind == D_TYPE) {
		nodes.v[n].a = intern_c(mod_shown(decls.v[d].mod));
		return resolve_type_name(n, allow_variant);
	}
	if (NA(n) == NONE && (d = prelude_type_decl(first)) != NONE) {
		nodes.v[n].a = intern_c(mod_shown(decls.v[d].mod));
		return resolve_type_name(n, allow_variant);
	}
	/* a bare variant name: point at its enum */
	for (u32 d2 = 0; d2 < decls.n; d2++) {
		if (decls.v[d2].kind != D_TYPE || decls.v[d2].mod != mod || TK(decls.v[d2].type) != TY_ENUM) continue;
		if (tfield_type(decls.v[d2].type, first, NULL, NULL) != NONE) {
			error_at(tok, "%s is not a type, write %s.%s", str_of(first), str_of(decls.v[d2].name), str_of(first));
			return TYPE_BAD;
		}
	}
	const char *nm = str_of(first);
	if (NA(n) == NONE && (!strcmp(nm, "Vec") || !strcmp(nm, "List"))) error_at(tok, "unknown type %s: write Array[T]", nm);
	else if (NA(n) == NONE && !strcmp(nm, "HashMap")) error_at(tok, "unknown type HashMap: write Map[K, V]");
	else if (NA(n) == NONE && !strcmp(nm, "Option")) error_at(tok, "unknown type Option: write ?T or Maybe[T]");
	else if (NA(n) == NONE && !strcmp(nm, "Some")) error_at(tok, "there is no Some constructor: write some(value)");
	else if (NA(n) == NONE && !strcmp(nm, "None")) error_at(tok, "there is no None value: write none");
	else error_at(tok, "unknown type %s%s", nm, did_you_mean(first, NEAR_TYPE, mod));
	return TYPE_BAD;
}
/* While the type declarations are filled no layout is final: laying out a struct now would freeze it
   before its fields are there. Own and NoCopy checks of containers and constraints wait here until every type is filled. */
/* ctx, ctx_type: inst_ctx and inst_ctx_type where the check was met, so its error names the instance */
typedef struct { TypeId t; u32 tok; int kind; u32 decl; StrId param; u32 ctx; int ctx_type; } OwnCheck;
static VEC(OwnCheck) own_checks;

/* Whether t is own, told without a layout while the declarations are filled: 1, 0, or -1 when that hangs on
   the fields of a generic instance still being filled. A plain declared type is own only when declared so
   (an own part there is an error of its own); an instance or a variant is own when a part is. */
static int own_known_in(TypeId t, TypeId *seen, u32 *nseen) {
	Type *ty = &types.v[t];
	if (ty->flags & TF_DONE) return (ty->flags & TF_OWN) != 0;
	if ((ty->flags & TF_DECLOWN) || ty->kind == TY_THREAD) return 1;
	switch (ty->kind) {
	case TY_ARRAY: case TY_CHANNEL: case TY_OPT: return own_known_in(ty->a, seen, nseen);
	case TY_MAP: return own_known_in(ty->b, seen, nseen);
	case TY_RESULT: {
		int a = own_known_in(ty->a, seen, nseen);
		if (a == 1) return 1;
		int b = own_known_in(ty->b, seen, nseen);
		return b == 1 ? 1 : (a < 0 || b < 0) ? -1 : 0;
	}
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET: {
		if (ty->kind != TY_ERRSET && ty->targs == NONE && !(ty->flags & TF_VARIANT)) return 0;
		if (ty->flags & TF_UNFILLED) return -1;
		/* a part met again adds nothing: what it holds is counted where it was first met */
		for (u32 i = 0; i < *nseen; i++) if (seen[i] == t) return 0;
		if (*nseen == 64) return -1;
		seen[(*nseen)++] = t;
		int unknown = 0;
		for (u32 i = 0; i < ty->count; i++) {
			int o = own_known_in(tfields.v[types.v[t].fields + i].type, seen, nseen);
			if (o == 1) return 1;
			if (o < 0) unknown = 1;
		}
		return unknown ? -1 : 0;
	}
	default: return 0;
	}
}
/* type_is_own outside a fill, own_known_in inside one */
static int own_now(TypeId t) {
	if (!filling_types) return type_is_own(t);
	TypeId seen[64]; u32 nseen = 0;
	return own_known_in(t, seen, &nseen);
}

/* own_now's -1 made a guess: through a container to the instance being filled, own when one of its arguments is */
static int own_guess(TypeId t) {
	int known = own_now(t);
	if (known >= 0) return known;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_ARRAY: case TY_CHANNEL: case TY_OPT: return own_guess(ty->a);
	case TY_MAP: return own_guess(ty->b);
	case TY_RESULT: return own_guess(ty->a) || own_guess(ty->b);
	default:
		if (ty->targs != NONE) for (u32 k = 0; k < extra.v[ty->targs]; k++) if (own_now(extra.v[ty->targs + 1 + k]) == 1) return 1;
		return 0;
	}
}

/* What waits for the fill when own_now cannot tell yet. A *fn's parameter mode is part of its type, so the
   mode is guessed from the instance's arguments and checked here once the instance is complete. */
typedef struct { TypeId fn; u32 param; u32 tok; u8 wrote; u8 check_mut; u32 ctx; int ctx_type; } FnParamCheck;
static VEC(FnParamCheck) fn_param_checks;
/* a #block parameter's own mark: blocks are not shared, so the mark is set in place */
typedef struct { TypeId block; u32 param; } BlockOwnFix;
static VEC(BlockOwnFix) block_own_fixes;
/* the own prefix of a written type: in_tparam for `own T` of a parameter, else a misplaced prefix's message */
typedef struct { TypeId t; u32 tok; StrId first; u8 in_tparam; u32 ctx; int ctx_type; } PrefixCheck;
static VEC(PrefixCheck) prefix_checks;

static int fill_checks_pending(void) {
	return own_checks.n || fn_param_checks.n || block_own_fixes.n || prefix_checks.n;
}
/* own: whether c.t is own, from own_now while filling or type_is_own after */
static void prefix_check_report(PrefixCheck c, int own) {
	if (c.in_tparam) {
		if (!own) error_at(c.tok, "%s is plain: own %s takes own types only", type_str(c.t), str_of(c.first));
	} else if (own) error_at(c.tok, "%s is own by what it holds: write %s", type_str(c.t), type_str(c.t));
	else error_at(c.tok, "%s is plain, write %s", type_str(c.t), type_str(c.t));
}
/* none of these checks instantiates a type, so no list grows while it is walked */
static void fill_checks_drain(void) {
	for (u32 i = 0; i < block_own_fixes.n; i++) {
		BlockOwnFix f = block_own_fixes.v[i];
		TField *pf = &tfields.v[types.v[f.block].fields + f.param];
		pf->offset = type_is_own(pf->type) ? 1u : 0u;
	}
	u32 save_ctx = inst_ctx; int save_ctx_type = inst_ctx_type;
	for (u32 i = 0; i < own_checks.n; i++) {
		OwnCheck c = own_checks.v[i];
		inst_ctx = c.ctx; inst_ctx_type = c.ctx_type;
		check_type_rule(c.t, c.tok, c.kind, c.decl, c.param);
	}
	for (u32 i = 0; i < prefix_checks.n; i++) {
		PrefixCheck c = prefix_checks.v[i];
		inst_ctx = c.ctx; inst_ctx_type = c.ctx_type;
		prefix_check_report(c, type_is_own(c.t));
	}
	for (u32 i = 0; i < fn_param_checks.n; i++) {
		FnParamCheck c = fn_param_checks.v[i];
		inst_ctx = c.ctx; inst_ctx_type = c.ctx_type;
		TField pf = tfields.v[types.v[c.fn].fields + c.param];
		int own = type_is_own(pf.type);
		if (c.check_mut && own) error_at(c.tok, "%s is own and writable already: write %s, not mut", type_str_bare(pf.type), type_str(pf.type));
		else if ((own ? 1u : c.wrote == 2 ? 2u : 0u) != pf.offset)
			error_at(c.tok, "%s is not complete here, so a *fn cannot tell whether it is own: take %s", type_str(pf.type), type_str(type_ptr(pf.type, 0)));
	}
	inst_ctx = save_ctx; inst_ctx_type = save_ctx_type;
	block_own_fixes.n = own_checks.n = prefix_checks.n = fn_param_checks.n = 0;
}
/* the container a Map key holds by value somewhere, which it could not be hashed by, or NULL */
static const char *key_container(TypeId t, int depth) {
	Type *ty = &types.v[t];
	if (depth > 64) return NULL;   /* a type that holds itself by value: its layout reports that */
	switch (ty->kind) {
	case TY_ARRAY: return "an Array";
	case TY_SLICE: return "a Slice";
	case TY_MAP: return "a Map";
	case TY_OPT: case TY_FIXED: return key_container(ty->a, depth + 1);
	case TY_RESULT: { const char *c = key_container(ty->a, depth + 1); return c ? c : key_container(ty->b, depth + 1); }
	case TY_STRUCT: case TY_ENUM: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) {
			const char *c = key_container(tfields.v[types.v[t].fields + i].type, depth + 1);
			if (c) return c;
		}
		return NULL;
	}
	return NULL;
}
static void check_type_rule(TypeId t, u32 tok, int kind, u32 decl, StrId param) {
	if (TK(t) == TY_BAD || TK(t) == TY_TPARAM) return;
	if (filling_types) { OwnCheck c = {t, tok, kind, decl, param, inst_ctx, inst_ctx_type}; vpush(own_checks, c); return; }
	switch (kind) {
	case TC_SLICE:
		if (type_is_own(t)) error_at(tok, "no slice of own elements: Slice[%s]", type_str(t));
		break;
	case TC_MAP_KEY: {
		const char *held = key_container(t, 0);
		if (type_is_own(t)) error_at(tok, "Map keys must be plain");
		else if (type_is_nocopy(t)) error_at(tok, "Map keys cannot be %s: it cannot be copied", type_str(t));
		else if (held) error_at(tok, "Map keys cannot hold %s: a key is hashed by value", held);
		break;
	}
	case TC_MAP_VAL:
		if (type_is_nocopy(t)) error_at(tok, "Map cannot hold %s: it cannot be copied", type_str(t));
		break;
	case TC_ARRAY:
		if (type_is_nocopy(t)) error_at(tok, "Array cannot hold %s: it cannot be copied", type_str(t));
		break;
	case TC_CHANNEL:
		if (type_is_nocopy(t)) error_at(tok, "Channel cannot hold %s: it cannot be copied", type_str(t));
		break;
	case TC_PLAIN_ARG:
		if (type_is_own(t)) error_at(tok, "%s requires plain %s, found %s", str_of(decls.v[decl].name), str_of(param), type_str(t));
		else if (type_is_nocopy(t)) error_at(tok, "%s requires plain %s, found %s (cannot be copied)", str_of(decls.v[decl].name), str_of(param), type_str(t));
		break;
	case TC_OWN_ARG:
		if (!type_is_own(t)) error_at(tok, "%s requires own %s, found %s", str_of(decls.v[decl].name), str_of(param), type_str(t));
		break;
	}
}

static TypeId resolve_type_name(u32 n, int allow_variant) {
	u32 rec = NB(n);
	u32 nn = extra.v[rec];
	StrId first = extra.v[rec + 1];
	u32 na = extra.v[rec + 1 + nn];
	u32 args = rec + 2 + nn;   /* extra may grow while an argument is resolved */
	u32 tok = NT(n);
	TypeId t = NONE;
	u32 mod = cur_mod;
	if (NA(n) == NONE) for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		/* a type parameter */
		if (na) error_at(tok, "%s is a type parameter and takes no type arguments", str_of(first));
		if (nn > 1) error_at(tok, "%s is a type parameter, it has no nested types", str_of(first));
		saw_tparam = 1;
		return tenv.types[k];
	}
	if (NA(n) != NONE) {
		mod = lookup_import(cur_mod, NA(n), tok);
		if (mod == NONE) return TYPE_BAD;
	}
	u32 d = module_lookup(mod, first);
	if (d != NONE && decls.v[d].kind == D_TYPE) {
		if (n >= tables_n) sema_tables_grow();
		node_ref[n] = d;
		mark_fn_used(d);   /* named: lint_unused_decls need not look for it */
	}
	if (d != NONE && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_GENERIC)) {
		if (mod != cur_mod) visible(d, tok);
		u32 prec = decl_tparams(d, NULL);
		u32 np = extra.v[prec];
		TypeId hint = generic_hint;
		if (hint != NONE && (types.v[hint].flags & TF_VARIANT)) hint = types.v[hint].a;
		if (na == 0) {
			if (hint != NONE && types.v[hint].decl == d && types.v[hint].targs != NONE) t = hint;
			else { error_at(tok, "%s needs its type arguments: %s[...]", str_of(first), str_of(first)); return TYPE_BAD; }
		} else {
			/* trailing mutability parameters may be left out: Slice[int] is Slice[int, ro] */
			u32 given = na;
			for (; na < np && tparam_is_bit(prec, na); na++) {}
			if (na != np) { error_at(tok, "%s takes %u type argument%s", str_of(first), np, np == 1 ? "" : "s"); return TYPE_BAD; }
			TypeId targ[16];
			for (u32 k = 0; k < given && k < 16; k++) targ[k] = resolve_type(extra.v[args + k]);
			for (u32 k = given; k < na && k < 16; k++) targ[k] = TYPE_BITRO;
			if (!targs_kinds_ok(d, targ, na, tok)) return TYPE_BAD;
			u32 save_mod = cur_mod; cur_mod = decls.v[d].mod;
			t = instantiate_type(d, targ, na, tok);
			cur_mod = save_mod;
		}
	} else if (d != NONE && decls.v[d].kind == D_TYPE) {
		if (mod != cur_mod) visible(d, tok);
		t = decls.v[d].type;
		if (na) error_at(tok, "%s takes no type arguments", str_of(first));
	} else if (NA(n) == NONE && is_builtin_type_name(first)) {
		if (first == S_Str) t = TYPE_STR;
		else if (first == S_String) t = TYPE_STRING;
		else if (first == S_Nothing) t = TYPE_NOTHING;
		else if (first == S_Never) t = TYPE_NEVER;
		else if (first == S_NoCopy) {
			t = TYPE_NOCOPY;
			if (types.v[t].decl != NONE) { if (n >= tables_n) sema_tables_grow(); node_ref[n] = types.v[t].decl; }
		} else if (first == S_Array) {
			if (na != 1) { error_at(tok, "Array takes one type: Array[T]"); return TYPE_BAD; }
			TypeId e = not_bit(resolve_type(extra.v[args]), tok);
			check_type_rule(e, tok, TC_ARRAY, NONE, NONE);
			t = type_array(e);
		} else if (first == S_Slice) {
			if (na != 1 && na != 2) { error_at(tok, "Slice takes a type and a mutability: Slice[T], Slice[T, mut]"); return TYPE_BAD; }
			TypeId e = not_bit(resolve_type(extra.v[args]), tok);
			check_type_rule(e, tok, TC_SLICE, NONE, NONE);
			u32 mb = 0;
			if (na == 2) {
				TypeId v = resolve_type(extra.v[args + 1]);
				if (TK(v) != TY_BIT && TK(v) != TY_TPARAM && TK(v) != TY_BAD) {
					error_at(tok, "Slice's second argument is a mutability, mut or ro, not %s", type_str(v));
					return TYPE_BAD;
				}
				mb = bit_of(v);
			}
			t = type_slice(e, mb);
			type_seed_fields(t);
		} else if (first == S_Map) {
			if (na != 2) { error_at(tok, "Map takes two types: Map[K, V]"); return TYPE_BAD; }
			TypeId k = not_bit(resolve_type(extra.v[args]), tok);
			TypeId v = not_bit(resolve_type(extra.v[args + 1]), tok);
			t = type_map(k, v);
			check_type_rule(k, tok, TC_MAP_KEY, NONE, NONE);
			check_type_rule(v, tok, TC_MAP_VAL, NONE, NONE);
		} else if (first == S_Maybe) {
			/* ?T is sugar for Maybe[T]: both are the same type */
			if (na != 1) { error_at(tok, "Maybe takes one type: Maybe[T]"); return TYPE_BAD; }
			t = type_opt(not_bit(resolve_type(extra.v[args]), tok));
		}
		if ((first == S_Str || first == S_String || first == S_Nothing || first == S_Never || first == S_NoCopy) && na) error_at(tok, "%s takes no type arguments", str_of(first));
	} else return type_name_missing(n, allow_variant, mod);
	for (u32 i = 1; i < nn; i++) {
		StrId vn = extra.v[rec + 1 + i];
		Type *ty = &types.v[t];
		if (ty->kind == TY_ENUM && allow_variant) {
			TypeId v = tfield_type(t, vn, NULL, NULL);
			if (v == NONE) { error_at(tok, "%s has no variant %s", type_str(t), str_of(vn)); return TYPE_BAD; }
			t = v;
		} else if (ty->kind == TY_ERRSET && allow_variant && tfield_type(t, vn, NULL, NULL) != NONE) {
			error_at(tok, "%s is a member of the set %s: write if e as %s", str_of(vn), type_str(t), str_of(vn)); return TYPE_BAD;
		} else { error_at(tok, "%s has no nested type %s", type_str(t), str_of(vn)); return TYPE_BAD; }
	}
	return t;
}

/* ---- build constants (std/build) ---- */
VecU32 build_flags_asked;
static int flag_on(StrId f) {
	for (u32 i = 0; i < n_build_flags; i++) if (!strcmp(build_flags[i], str_of(f))) return 1;
	return 0;
}
/* a checked build::flag("name") call: its value */
int build_flag_call(u32 n) {
	u32 a = NK(n) == N_DOTCALL ? NA(n) : extra.v[NB(n)] ? extra.v[NB(n) + 1] : NONE;
	return a != NONE && NK(a) == N_STR && flag_on(NA(a));
}

/* A compile-time bool: true, false, a non-mut static whose initializer is one (std/build's are), a
   build::flag("name") call, or those joined by not, and, or. 1 or 0, or -1 when n is not one. A checked
   name goes by its node_ref; an unchecked one (a fixed array's length) is looked up in module m. Only the
   left side of and/or may decide alone: `f() and false` still calls f. */
static COLD int const_bool(u32 m, u32 n, int depth) {
	switch (NK(n)) {
	case N_BOOL: return NX(n) != 0;
	case N_IDENT: case N_QUAL: {
		if (depth >= 8 || (node_cfl[n] & C_BUILTIN)) return -1;
		u32 d = node_ref[n];
		if (node_ref[n] == NONE) {
			u32 dm = m;
			if (NK(n) == N_QUAL && (dm = qual_module(m, NA(n))) == NONE) return -1;
			StrId name = NK(n) == N_QUAL ? NB(n) : NA(n);
			d = module_lookup(dm, name);
			if (d == NONE && parsed_use) d = NK(n) == N_IDENT ? use_lookup(m, name, NONE) : NONE;
		}
		if (d == NONE || decls.v[d].kind != D_STATIC || (NF(decls.v[d].node) & F_MUT)) return -1;
		return const_bool(decls.v[d].mod, NA(decls.v[d].node), depth + 1);
	}
	case N_UN: {
		if (NX(n) != T_NOT) return -1;
		int v = const_bool(m, NA(n), depth);
		return v < 0 ? -1 : !v;
	}
	case N_BIN: {
		if (NX(n) != T_AND && NX(n) != T_OR) return -1;
		int a = const_bool(m, NA(n), depth);
		if (a < 0) return -1;
		return a == (NX(n) == T_OR) ? a : const_bool(m, NB(n), depth);
	}
	case N_CALL: {
		if (node_cfl[n] & C_BUILTIN) return node_ref[n] == BI_BUILD_FLAG ? build_flag_call(n) : -1;
		u32 c = NA(n), rec = NB(n);
		if (node_ref[c] != NONE || NK(c) != N_QUAL || extra.v[rec] != 1 || NK(extra.v[rec + 1]) != N_STR) return -1;
		u32 dm = qual_module(m, NA(c));
		if (dm == NONE || !mods.v[dm].is_std || strcmp(str_of(mods.v[dm].std_name), "build") || strcmp(str_of(NB(c)), "flag")) return -1;
		return flag_on(NA(extra.v[rec + 1]));
	}
	}
	return -1;
}

/* the node ranges of if-arms a build constant rules out: prune_fns reaches no function from them */
static VecU32 dead_nodes;   /* lo, hi pairs */
static int have_build;      /* the program imports std/build: only then does an if fold, so others pay nothing */

/* the nodes a function owns beyond its parsed ones: an instance's reparsed body, the nodes checking made */
typedef struct { u32 d, lo, hi; } NodeSpan;
static VEC(NodeSpan) fn_spans;
static void push_span(u32 d, u32 lo, u32 hi) { NodeSpan sp = {d, lo, hi}; vpush(fn_spans, sp); }

/* A compile-time integer: a literal, #enum_count(T), an ALL_CAPS constant (a non-mut static whose initializer
   is one, here or in module m's imports), or those joined by + - * / % << >> & | ^ and unary -. Folded exactly, as every
   constant is. Returns 1, or with *bad at the offending node 0 when n is not one, CONST_OVERFLOW when a
   value does not fit int, CONST_DIV_ZERO for a division by zero, CONST_SHIFT for a shift count outside 0 to 63,
   CONST_REPORTED when the error is already reported, CONST_TPARAM for #enum_count of a generic's placeholder T0. */
enum { CONST_OVERFLOW = -1, CONST_DIV_ZERO = -2, CONST_SHIFT = -3, CONST_REPORTED = -4, CONST_TPARAM = -5 };
static u32 enum_count_of(TypeId t, u32 tok);
static int const_int(u32 m, u32 n, int depth, i64 *out, u32 *bad) {
	*bad = n;
	switch (NK(n)) {
	case N_INT: {
		u64 v = nums.v[NA(n)];
		if (v > (u64)INT64_MAX) return 0;
		*out = (i64)v;
		return 1;
	}
	case N_IDENT: case N_QUAL: {
		if (depth >= 8) return 0;
		u32 dm = m;
		if (NK(n) == N_QUAL && (dm = lookup_import(m, NA(n), NT(n))) == NONE) return 0;
		StrId name = NK(n) == N_QUAL ? NB(n) : NA(n);
		u32 d = module_lookup(dm, name);
		if (d == NONE && parsed_use) d = NK(n) == N_IDENT ? use_lookup(m, name, NONE) : NONE;
		if (d == NONE || decls.v[d].kind != D_STATIC || (NF(decls.v[d].node) & F_MUT)) return 0;
		if (depth == 0) visible(d, NT(n));
		return const_int(decls.v[d].mod, NA(decls.v[d].node), depth + 1, out, bad);
	}
	case N_SIZEOF: {   /* #enum_count(T), with T read where it is written: a constant's sees no generic's parameters */
		if (NX(n) != 2) return 0;
		u32 save_mod = cur_mod; cur_mod = m;
		TEnv save_env = tenv;
		if (depth > 0) tenv.n = 0;
		TypeId t = resolve_type(NA(n));
		tenv = save_env; cur_mod = save_mod;
		if (t != TYPE_BAD && TK(t) == TY_TPARAM) return CONST_TPARAM;
		/* in a constant's initializer the error is the constant's own check's to report */
		if (t == TYPE_BAD || TK(t) != TY_ENUM) { if (depth == 0) enum_count_of(t, NT(n)); return CONST_REPORTED; }
		*out = enum_count_of(t, NT(n));
		return 1;
	}
	case N_IF: {   /* if build::WASM then 1024 else 65536 */
		u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
		int c = const_bool(m, NA(n), depth);
		if (c < 0 || els == NONE) return 0;
		return const_int(m, c ? then : els, depth, out, bad);
	}
	case N_UN: {
		i64 v; int ok;
		if (NX(n) != T_MINUS) return 0;
		if ((ok = const_int(m, NA(n), depth, &v, bad)) <= 0) return ok;
		*bad = n;
		return sub_ovf64(0, v, out) ? CONST_OVERFLOW : 1;
	}
	case N_BIN: {
		i64 a, b, r = 0; int ok;
		if ((ok = const_int(m, NA(n), depth, &a, bad)) <= 0 || (ok = const_int(m, NB(n), depth, &b, bad)) <= 0) return ok;
		*bad = n;
		switch (NX(n)) {
		case T_PLUS: if (add_ovf64(a, b, &r)) return CONST_OVERFLOW; break;
		case T_MINUS: if (sub_ovf64(a, b, &r)) return CONST_OVERFLOW; break;
		case T_STAR: if (mul_ovf64(a, b, &r)) return CONST_OVERFLOW; break;
		/* MIN / -1 does not fit, and the machine traps on it; MIN % -1 is 0 */
		case T_SLASH: if (b == 0) return CONST_DIV_ZERO; if (b == -1) { if (sub_ovf64(0, a, &r)) return CONST_OVERFLOW; } else r = a / b; break;
		case T_PERCENT: if (b == 0) return CONST_DIV_ZERO; r = b == -1 ? 0 : a % b; break;
		case T_SHL:
			if (b < 0 || b > 63) return CONST_SHIFT;
			if (mul_ovf64(a, (i64)1 << (b < 63 ? b : 62), &r) || (b == 63 && add_ovf64(r, r, &r))) return CONST_OVERFLOW;
			break;
		case T_SHR: if (b < 0 || b > 63) return CONST_SHIFT; r = a >> b; break;
		case T_AMP: r = a & b; break;
		case T_PIPE: r = a | b; break;
		case T_CARET: r = a ^ b; break;
		default: return 0;
		}
		*out = r;
		return 1;
	}
	}
	return 0;
}

/* #enum_count(T): the variants of enum t; 0 after an error. Read from the declaration, which a constant may
   reach before the enum's variants are filled in */
static u32 enum_count_of(TypeId t, u32 tok) {
	if (t == TYPE_BAD) return 0;
	if (TK(t) != TY_ENUM) { error_at(tok, "#enum_count takes an enum type, not %s", type_str(t)); return 0; }
	return NB(decls.v[types.v[t].decl].node);
}

/* ---- written types: a type node to its TypeId ---- */

/* const_int with its failure reported; what_ok names what n may be, for the message when it is none of those.
   CONST_TPARAM is passed on when tparam_ok, else it is an error like any other type that is not an enum. */
static int const_int_reported(u32 m, u32 n, i64 *out, const char *what_ok, int tparam_ok) {
	u32 bad;
	int ok = const_int(m, n, 0, out, &bad);
	if (ok == CONST_REPORTED) return 0;
	if (ok == CONST_TPARAM) {
		if (tparam_ok) return CONST_TPARAM;
		u32 save_mod = cur_mod; cur_mod = m;
		enum_count_of(resolve_type(NA(bad)), NT(bad));
		cur_mod = save_mod;
		return 0;
	}
	if (ok < 0) {
		error_at(NT(bad), ok == CONST_OVERFLOW ? "constant overflows 64 bits" : ok == CONST_DIV_ZERO ? "division by zero in a constant"
			: "a shift count must be 0 to 63");
		return 0;
	}
	if (!ok) {
		if ((NK(bad) == N_IDENT || NK(bad) == N_QUAL) && NK(n) == NK(bad))
			error_at(NT(bad), "%s is not an integer constant", str_of(NK(bad) == N_QUAL ? NB(bad) : NA(bad)));
		else error_at(NT(bad), "%s", what_ok);
		return 0;
	}
	return 1;
}

/* the value of a fixed array's length: a const_int; -1 after an error */
static i64 fixed_len(u32 m, u32 n) {
	i64 v;
	if (const_int_reported(m, n, &v, "the length of a fixed array is an integer literal or an ALL_CAPS constant (a global let made of those)", 0) != 1) return -1;
	if (v > 0x7fffffffll) { error_at(NT(n), "the length %lld is too large", (long long)v); return -1; }
	if (v < 0) { error_at(NT(n), "a fixed array needs a length greater than 0"); return -1; }
	return v;
}

/* the bit count of #uint_for_bits(N): a const_int from 1 to 64; -1 after an error, 0 when N is #enum_count of a placeholder */
static i64 uint_bits_count(u32 m, u32 n) {
	i64 v;
	int ok = const_int_reported(m, n, &v, "#uint_for_bits takes an integer literal, an ALL_CAPS constant, #enum_count(T) or arithmetic on those", 1);
	if (ok == CONST_TPARAM) return 0;
	if (!ok) return -1;
	if (v < 1 || v > 64) { error_at(NT(n), "#uint_for_bits takes a bit count in 1..=64, got %lld", (long long)v); return -1; }
	return v;
}

/* *fn types are structural: one TypeId per parameter list and result, so equal spellings are one type */
static VecU32 fnptr_types;
/* own[k]: the parameter's mode, 1 own, 2 mut (a writable copy), 0 read-only; part of the type, kept in the field's offset */
static TypeId fnptr_intern(u32 np, const TypeId *pt, const u8 *own, TypeId ret, int alloc, int is_unsafe) {
	u32 marks = (alloc ? TF_ALLOC : 0) | (is_unsafe ? TF_UNSAFE : 0);
	for (u32 i = 0; i < fnptr_types.n; i++) {
		TypeId t = fnptr_types.v[i];
		Type *ty = &types.v[t];
		if (ty->count != np || ty->b != ret || (ty->flags & (TF_ALLOC | TF_UNSAFE)) != marks) continue;
		u32 k;
		for (k = 0; k < np; k++) { TField f = tfields.v[ty->fields + k]; if (f.type != pt[k] || f.offset != own[k]) break; }
		if (k == np) return t;
	}
	TypeId t = type_new(TY_FNPTR, NONE);
	types.v[t].fields = tfields.n; types.v[t].count = np;
	for (u32 k = 0; k < np; k++) { TField f = {NONE, pt[k], own[k], NONE, 0}; vpush(tfields, f); }
	types.v[t].b = ret;
	types.v[t].flags |= marks;
	type_layout(t, NONE);
	vpush(fnptr_types, t);
	return t;
}

/* A type declared own struct, enum or error is written `own T` wherever a value of it is typed, and only
   such a type is: a container is own by what it holds. A type parameter is `T`, which may turn out
   plain or own, or `own T`, which takes own types only. What a pointer points at is not owned through
   it, so there the word is left out, *File (resolve_type). The prefix is checked here, in type position
   only: a constructor File(fd = 1) is a value, own there is the hand-over mark. */
static void check_own_prefix(u32 n, TypeId t) {
	int wrote = (NF(n) & F_OWN) != 0;
	if (t == TYPE_BAD || t == NONE) return;
	StrId first = extra.v[NB(n) + 1];
	if (NA(n) == NONE) for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		if (wrote && TK(t) != TY_TPARAM) {
			PrefixCheck c = {t, NT(n), first, 1, inst_ctx, inst_ctx_type};
			int own = own_now(t);
			if (own < 0) vpush(prefix_checks, c);
			else if (!own) prefix_check_report(c, 0);
		}
		return;
	}
	Type *ty = &types.v[t];
	if (ty->flags & TF_VARIANT) ty = &types.v[ty->a];
	int need = (ty->flags & TF_DECLOWN) || ty->kind == TY_THREAD;
	if (need == wrote) return;
	if (need) { error_at(NT(n), "%s is own, write %s", type_str_bare(t), type_str(t)); return; }
	PrefixCheck c = {t, NT(n), first, 0, inst_ctx, inst_ctx_type};
	int own = own_now(t);
	if (own < 0) vpush(prefix_checks, c);
	else prefix_check_report(c, own);
}

/* T or SomeEnum: the error declarations to write, one per variant with its fields, and the set over them */
static COLD void enum_as_error(u32 tok, TypeId e) {
	u32 un = decls.v[types.v[e].decl].node;
	char b[1024]; size_t l = 0;
	const char *en = str_of(types.v[e].name);
	buf_addf(b, sizeof b, &l, "%s is an enum; after | comes an error: write", en);
	u32 nv = NB(un) < 6 ? NB(un) : 6;
	for (u32 i = 0; i < nv && l < 800; i++) {
		u32 v = extra.v[NA(un) + i], t = NT(v);
		Module *m = &mods.v[toks.v[t].mod];
		const char *vn = str_of(TOKSTR(t));
		buf_addf(b, sizeof b, &l, "%s error %s", i ? "," : "", vn);
		if (NF(v) & F_HASFIELDS) {   /* the { ... } as written */
			u32 a = t + 1, z = a; int depth = 0;
			for (; z < m->tok_end; z++) { int k = toks.v[z].kind; if (k == T_LBRACE) depth++; else if (k == T_RBRACE && --depth == 0) break; }
			u32 from = toks.v[a].off, to = toks.v[z].off + 1;
			if (to > from && to - from < 200) buf_addf(b, sizeof b, &l, " %.*s", (int)(to - from), m->src + from);
		} else if (NA(v) != NONE) {   /* Circle: f64 */
			u32 a = t + 2, z = a;
			while (z + 1 < m->tok_end && toks.v[z + 1].kind != T_COMMA && toks.v[z + 1].kind != T_NL && toks.v[z + 1].kind != T_RBRACE) z++;
			u32 from = toks.v[a].off, to = toks.v[z].off + tok_len(z);
			if (to > from && to - from < 200) buf_addf(b, sizeof b, &l, " { value: %.*s }", (int)(to - from), m->src + from);
		}
	}
	if (nv < NB(un)) buf_addf(b, sizeof b, &l, ", ...");
	if (l < 900) buf_addf(b, sizeof b, &l, " and error %s = ", en);
	for (u32 i = 0; i < nv && l < 1000; i++) buf_addf(b, sizeof b, &l, "%s%s", i ? " | " : "", str_of(TOKSTR(NT(extra.v[NA(un) + i]))));
	error_at(tok, "%s", b);
}

static TypeId resolve_union(u32 n);

static TypeId resolve_type(u32 n) {
	switch (NK(n)) {
	case N_TY_RESOLVED: return NA(n);
	case N_TY_TEXT: return TYPE_TEXT;
	case N_TY_NUM:
		if (NF(n) & F_OWN) error_at(NT(n), "%s is plain, write %s", type_str(num_type_of_kw(NX(n))), type_str(num_type_of_kw(NX(n))));
		return num_type_of_kw(NX(n));
	case N_TY_FIXED: {
		i64 len = fixed_len(cur_mod, NB(n));
		TypeId e = not_bit(resolve_type(NA(n)), NT(n));
		if (len < 0) return TYPE_BAD;
		if (len == 0) { error_at(NT(NB(n)), "a fixed array needs a length greater than 0"); return TYPE_BAD; }
		return type_fixed(e, (u32)len, NT(n));
	}
	case N_TY_PTR: {
		u32 to = NA(n);
		TypeId t;
		if (NK(to) == N_TY_NAME) {
			/* a pointer does not own what it points at, so the word is not written there: *File, *mut File */
			t = resolve_type_name(to, 1);
			if ((NF(to) & F_OWN) && t != TYPE_BAD && t != NONE)
				error_at(NT(to), "a pointer does not own what it points at: write *%s%s", NB(n) ? "m " : NF(n) & F_MUT ? "mut " : "", type_str_bare(t));
		} else t = resolve_type(to);
		t = not_bit(t, NT(n));
		if (TK(t) == TY_TEXT) error_at(NT(n), "#text cannot be stored behind a pointer");
		if (NB(n)) {   /* *m T: as writable as what m is bound to; a placeholder while the arguments are inferred */
			TypeId v = tenv_bit(NB(n) - 1, NT(n));
			if (v == NONE) return TYPE_BAD;
			if (TK(v) == TY_TPARAM) return type_ptr_bit(t, types.v[v].a);
			return type_ptr(t, v == TYPE_BITMUT);
		}
		return type_ptr(t, NF(n) & F_MUT);
	}
	case N_TY_UINT_BITS: {
		i64 count = uint_bits_count(cur_mod, NA(n));
		if (count < 0) return TYPE_BAD;
		if (count == 0) return TYPE_U64;   /* a generic's signature read with placeholders: each instance has its own width */
		return count <= 8 ? TYPE_U8 : count <= 16 ? TYPE_U16 : count <= 32 ? TYPE_U32 : TYPE_U64;
	}
	case N_TY_BIT: {
		if (NX(n) == BIT_RO) return TYPE_BITRO;
		if (NX(n) == BIT_MUT) return TYPE_BITMUT;
		TypeId v = tenv_bit(NA(n), NT(n));
		return v == NONE ? TYPE_BAD : v;
	}
	case N_TY_OPT: return type_opt(not_bit(resolve_type(NA(n)), NT(n)));
	case N_TY_RESULT: return resolve_union(n);
	case N_TY_NAME: { TypeId t = resolve_type_name(n, 1); check_own_prefix(n, t); return t; }
	case N_TY_ANY: return TYPE_BAD;   /* `...` and #any: the builtin checks that parameter itself */
	case N_TY_ANON: {
		u32 nf = NB(n);
		TField fs_small[16];
		TField *fs = nf > 16 ? xrealloc(NULL, nf * sizeof *fs) : fs_small;
		for (u32 i = 0; i < nf; i++) {
			u32 fn = extra.v[NA(n) + i];
			TField f = {TOKSTR(NT(fn)), resolve_type(NA(fn)), 0, NT(fn), 0};
			fs[i] = f;
		}
		/* identical anonymous structs are one type */
		for (TypeId o = TYPE_FIXED_COUNT; o < types.n; o++) {
			Type *a = &types.v[o];
			if (a->kind != TY_STRUCT || a->name != NONE || a->count != nf || (a->flags & TF_VARIANT)) continue;
			int same = 1;
			for (u32 i = 0; i < nf && same; i++)
				same = tfields.v[a->fields + i].name == fs[i].name && tfields.v[a->fields + i].type == fs[i].type;
			if (same) { if (fs != fs_small) free(fs); return o; }
		}
		TypeId t = type_new(TY_STRUCT, NONE);
		types.v[t].fields = tfields.n; types.v[t].count = nf;
		for (u32 i = 0; i < nf; i++) vpush(tfields, fs[i]);
		if (fs != fs_small) free(fs);
		if (!filling_types) type_layout(t, NT(n));
		return t;
	}
	case N_TY_FN: {
		u32 rec = NA(n);
		u32 ps = extra.v[rec], np = extra.v[rec + 1], ret = extra.v[rec + 2];
		TypeId pt[64]; u8 own[64];
		u32 first_check = fn_param_checks.n;
		if (np > 64) np = 64;
		for (u32 i = 0; i < np; i++) {
			u32 p = extra.v[ps + i];
			saw_tparam = 0;
			pt[i] = resolve_type(NA(p));
			int wrote = (NF(p) & F_OWN) ? 1 : (NF(p) & F_MUT) ? 2 : 0;
			if (TK(pt[i]) == TY_BLOCK || TK(pt[i]) == TY_TEXT) {
				error_at(NT(p), "a *fn cannot take a #block: a function with one is inline and has no address");
				pt[i] = TYPE_BAD;
			}
			int is_own = own_now(pt[i]), guessed = is_own < 0;
			if (guessed) {
				/* an instance still being filled: guess from its arguments, fill_checks_drain checks the guess */
				is_own = own_guess(pt[i]);
				FnParamCheck c = {NONE, i, NT(p), (u8)wrote, (u8)(wrote == 2 && !saw_tparam), inst_ctx, inst_ctx_type};
				vpush(fn_param_checks, c);
			}
			if (wrote && TK(pt[i]) == TY_PTR) error_at(NT(p), "a pointer parameter cannot be %s", wrote == 1 ? "own" : "mut");
			else if (wrote == 1) error_at(NT(p), "own is on the type: write %s", type_str(pt[i]));
			else if (wrote == 2 && is_own && !saw_tparam && !guessed)
				error_at(NT(p), "%s is own and writable already: write %s, not mut", type_str_bare(pt[i]), type_str(pt[i]));
			own[i] = is_own ? 1 : wrote == 2 ? 2 : 0;   /* the mode follows the type: own consumes, mut is a writable copy */
		}
		TypeId rty = ret == NONE ? TYPE_NOTHING : resolve_type(ret);
		TypeId ft = fnptr_intern(np, pt, own, rty, (NF(n) & F_ALLOCFN) != 0, (NF(n) & F_UNSAFEFN) != 0);
		/* this *fn's checks: those of a *fn nested in a parameter or the result have theirs already */
		for (u32 k = first_check; k < fn_param_checks.n; k++) if (fn_param_checks.v[k].fn == NONE) fn_param_checks.v[k].fn = ft;
		return ft;
	}
	case N_TY_BLOCK: {
		u32 rec = NA(n);
		u32 ps = extra.v[rec], np = extra.v[rec + 1], ret = extra.v[rec + 2];
		TypeId t = type_new(TY_BLOCK, NONE);
		types.v[t].fields = tfields.n; types.v[t].count = np;
		for (u32 i = 0; i < np; i++) { u32 p = extra.v[ps + i]; TField f = {TOKSTR(NT(p)), TYPE_BAD, 0, NT(p), 0}; vpush(tfields, f); }
		for (u32 i = 0; i < np; i++) {
			u32 p = extra.v[ps + i];
			saw_tparam = 0;
			TypeId pty = resolve_type(NA(p));
			tfields.v[types.v[t].fields + i].type = pty;
			int is_own = own_now(pty);
			tfields.v[types.v[t].fields + i].offset = is_own == 1 ? 1u : 0u;   /* an own value is handed to the block */
			if (is_own < 0) { BlockOwnFix fix = {t, i}; vpush(block_own_fixes, fix); }
			if (NF(p) & F_OWN) error_at(NT(p), "own is on the type: write %s: %s", str_of(TOKSTR(NT(p))), type_str(pty));
		}
		TypeId rty = ret == NONE ? TYPE_NOTHING : resolve_type(ret);
		types.v[t].b = rty;
		types.v[t].flags |= TF_DONE;
		return t;
	}
	}
	error_at(NT(n), "expected a type");
	return TYPE_BAD;
}

/* priv_default: the fields of a struct declaration are private unless marked pub; error and variant fields are public */
static void fill_fields(TypeId t, u32 start, u32 count, int priv_default) {
	types.v[t].fields = tfields.n; types.v[t].count = count;
	for (u32 i = 0; i < count; i++) {
		u32 f = extra.v[start + i];
		for (u32 j = 0; j < i; j++) if (tfields.v[types.v[t].fields + j].name == TOKSTR(NT(f)))
			error_at(NT(f), "field %s declared twice", str_of(TOKSTR(NT(f))));
		TField tf = {TOKSTR(NT(f)), TYPE_BAD, 0, NT(f), (u8)(priv_default && !(NF(f) & F_PUB))}; vpush(tfields, tf);
	}
	/* resolve_type may grow tfields */
	for (u32 i = 0; i < count; i++) {
		TypeId fty = resolve_type(NA(extra.v[start + i]));
		if (TK(fty) == TY_TEXT) error_at(NT(extra.v[start+i]), "#text is only a function parameter, it cannot be stored in a field");
		tfields.v[types.v[t].fields + i].type = fty;
	}
}
