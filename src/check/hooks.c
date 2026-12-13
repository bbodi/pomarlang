/* Compile-time open functions. The declaration owns the signature and the dispatch
   index. Implementations also keep their ordinary entries in the module scope. */
enum HookKind {
	H_ADD, H_SUB, H_MUL, H_DIV, H_REM, H_NEG, H_EQ, H_CMP, H_HASH,
	H_INDEX, H_INDEX_MUT, H_EACH, H_EACH_MUT, H_FMT, H_ITER, H_TO_JSON, H_FROM_JSON, H_COUNT
};
static const char *hook_names[H_COUNT] = {
	"add", "sub", "mul", "div", "rem", "neg", "eq", "cmp", "hash",
	"index", "index_mut", "each", "each_mut", "fmt", "iter", "to_json", "from_json"
};
static u32 std_hooks[H_COUNT];
typedef struct {
	u32 params, count;
	TypeId ret;
	int return_key;
} HookSignature;
static VEC(HookSignature) hook_sigs;
static VecU32 hook_params;
static u32 hook_groups;

static int is_hook_decl(u32 d) {
	return d != NONE && decls.v[d].kind == D_FN && NX(decls.v[d].node) == FN_DECL;
}

static TypeId hook_bit(u32 bit) {
	return bit < 2 ? (bit ? TYPE_BITMUT : TYPE_BITRO) : type_tparam(bit - 2);
}

/* Exact structural matching, including repeated parameters and mutability bits.
   p and a can both contain placeholders: the bindings belong only to p. */
static int hook_match(TypeId p, TypeId a, TypeId bound[16]) {
	if (p == TYPE_BAD || a == TYPE_BAD || a == NONE || p == NONE) return 0;
	Type pt = types.v[p], at = types.v[a];
	if (pt.kind == TY_TPARAM) {
		if (bound[pt.a] == NONE) bound[pt.a] = a;
		return bound[pt.a] == a;
	}
	if (pt.kind != at.kind) return 0;
	switch (pt.kind) {
	case TY_PTR: case TY_SLICE:
		return hook_match(hook_bit(pt.b), hook_bit(at.b), bound) && hook_match(pt.a, at.a, bound);
	case TY_FIXED: return pt.b == at.b && hook_match(pt.a, at.a, bound);
	case TY_THREAD: case TY_CHANNEL: case TY_ARRAY: case TY_OPT: return hook_match(pt.a, at.a, bound);
	case TY_RESULT: case TY_MAP: return hook_match(pt.a, at.a, bound) && hook_match(pt.b, at.b, bound);
	case TY_STRUCT: case TY_ENUM:
		if (pt.targs == NONE || at.targs == NONE) return p == a;
		if (pt.decl != at.decl || extra.v[pt.targs] != extra.v[at.targs]) return 0;
		for (u32 i = 1; i <= extra.v[pt.targs]; i++)
			if (!hook_match(extra.v[pt.targs + i], extra.v[at.targs + i], bound)) return 0;
		return 1;
	case TY_BLOCK: case TY_FNPTR:
		if (pt.count != at.count || ((pt.flags ^ at.flags) & (TF_ALLOC | TF_UNSAFE))) return 0;
		for (u32 i = 0; i < pt.count; i++) {
			TField pf = tfields.v[pt.fields + i], af = tfields.v[at.fields + i];
			if ((pt.kind == TY_FNPTR && pf.offset != af.offset) || !hook_match(pf.type, af.type, bound)) return 0;
		}
		return hook_match(pt.b, at.b, bound);
	default: return p == a;
	}
}

static void hook_signature(u32 d, TypeId *params, TypeId *ret) {
	u32 n = decls.v[d].node, rec = NA(n), ps = extra.v[rec], np = extra.v[rec + 1];
	if (!(decls.v[d].flags & DF_GENERIC)) {
		Sig s = sigs.v[decls.v[d].aux];
		for (u32 i = 0; i < np; i++) params[i] = sparams.v[s.pstart + i].type;
		*ret = s.ret;
		return;
	}
	TEnv save = tenv;
	u32 tp = decl_tparams(d, NULL);
	tenv.n = extra.v[tp];
	for (u32 i = 0; i < tenv.n; i++) { tenv.names[i] = tparam_name(tp, i); tenv.types[i] = type_tparam(i); }
	cur_mod = decls.v[d].mod;
	for (u32 i = 0; i < np; i++) params[i] = resolve_type(NA(extra.v[ps + i]));
	*ret = extra.v[rec + 2] == NONE ? TYPE_NOTHING : resolve_type(extra.v[rec + 2]);
	tenv = save;
}

static TypeId hook_base(TypeId t) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	return types.v[t].flags & TF_VARIANT ? types.v[t].a : t;
}

/* Two private namespaces in the existing integer-pair hash table. The first
   indexes (declaration, nominal identity), the second (that group, module).
   Nominal declarations distinguish identically spelled types in different modules. */
static u32 hook_nominal(TypeId t) {
	u32 td = types.v[t].decl;
	return td == NONE ? TK(t) : 0x80000000u | td;
}
static u32 hook_group(u32 hook, TypeId t) {
	return module_lookup(0x80000000u | hook, hook_nominal(t));
}
static u32 impl_in(u32 hook, TypeId t, u32 mod) {
	if (hook == NONE || mod == NONE) return NONE;
	u32 g = hook_group(hook, t);
	return g == NONE ? NONE : module_lookup(0x40000000u | g, mod);
}

static u32 exact_impl(u32 hook, TypeId t) {
	u32 td = types.v[t].decl;
	u32 owner = td == NONE ? NONE : decls.v[td].mod;
	u32 where[] = {owner, cur_mod, inst_mod, decls.v[hook].mod};
	for (u32 i = 0; i < 4; i++) {
		u32 d = impl_in(hook, t, where[i]);
		if (d != NONE && ((decls.v[d].flags & DF_PUB) || where[i] == cur_mod || where[i] == inst_mod)) return d;
	}
	return NONE;
}
static TypeId slice_elem_of(TypeId src);
static u32 lookup_impl(u32 hook, TypeId target) {
	if (hook == NONE || target == NONE || target == TYPE_BAD) return NONE;
	TypeId t = hook_base(target);
	u32 d = exact_impl(hook, t);
	if (d == NONE && TK(t) == TY_STRING) d = exact_impl(hook, TYPE_STR);
	if (d == NONE && TK(t) != TY_SLICE) {
		TypeId elem = slice_elem_of(t);
		if (elem != NONE) d = exact_impl(hook, type_slice(elem, 0));
	}
	return d;
}
static u32 std_impl(enum HookKind k, TypeId target) { return lookup_impl(std_hooks[k], target); }

static void register_hook(u32 d) {
	u32 rec = NA(decls.v[d].node), np = extra.v[rec + 1];
	u32 tp = decl_tparams(d, NULL);
	if (tp == NONE || !extra.v[tp] || tparam_is_bit(tp, 0)) {
		error_at(decls.v[d].tok, "#decl needs a first type parameter for dispatch");
		return;
	}
	if (np > 64 || extra.v[tp] > 16) return;   /* parse_params reported the limit */
	HookSignature h = {hook_params.n, np, TYPE_BAD, 0};
	TypeId p[64], bound[16];
	hook_signature(d, p, &h.ret);
	for (u32 i = 0; i < np; i++) vpush(hook_params, p[i]);
	memset(bound, 0xff, sizeof bound);
	if (np) hook_match(p[0], p[0], bound);
	if (bound[0] == NONE) {
		h.return_key = 1;
		hook_match(h.ret, h.ret, bound);
		if (bound[0] == NONE) error_at(decls.v[d].tok, "the dispatch type must occur in the first parameter or result of #decl");
	}
	decls.v[d].aux2 = hook_sigs.n;
	vpush(hook_sigs, h);
}

static void register_impl(u32 d) {
	u32 n = decls.v[d].node, rec = NA(n), tok = extra.v[rec + 5];
	cur_mod = decls.v[d].mod;
	u32 m = lookup_import(cur_mod, TOKSTR(tok), tok);
	if (m == NONE || toks.v[tok + 1].kind != T_COLONCOLON) return;
	u32 hook = module_lookup(m, TOKSTR(tok + 2));
	const char *mod = str_of(TOKSTR(tok)), *name = str_of(TOKSTR(tok + 2));
	if (!is_hook_decl(hook)) {
		error_at(tok, "#impl(%s::%s) needs a #decl fn: %s", mod, name, hook == NONE ? "unknown hook" : "the target is not a #decl fn");
		return;
	}
	if (!visible(hook, tok) || decls.v[hook].aux2 == NONE) return;
	decls.v[d].hook = hook;
	HookSignature h = hook_sigs.v[decls.v[hook].aux2];
	TypeId params[64], ret, bound[16];
	memset(bound, 0xff, sizeof bound);
	u32 np = extra.v[rec + 1], tp = decl_tparams(d, NULL);
	if (h.count != np) {
		error_at(tok, "signature mismatch for #impl(%s::%s): expected %u parameters, found %u", mod, name, h.count, np);
		return;
	}
	if (tp != NONE && extra.v[tp] > 16) return;
	hook_signature(d, params, &ret);
	u32 ps = extra.v[NA(decls.v[hook].node)];
	for (u32 i = 0; i < np; i++) {
		u32 param = extra.v[ps + i], impl = extra.v[extra.v[rec] + i], tn = NA(param);
		TypeId p = hook_params.v[h.params + i], a = params[i];
		const char *param_name = str_of(TOKSTR(NT(param)));
		if ((NF(param) ^ NF(impl)) & (F_MUT | F_OWN)) {
			error_at(tok, "signature mismatch for #impl(%s::%s): parameter %s has a different mut or own mode", mod, name, param_name);
			return;
		}
		int matches = NK(tn) == N_TY_BLOCK && NX(tn) ?
			TK(a) == TY_BLOCK && hook_match(types.v[p].b, types.v[a].b, bound) : hook_match(p, a, bound);
		if (!matches) {
			const char *want, *got;
			type_str_pair(p, a, &want, &got);
			error_at(tok, "signature mismatch for #impl(%s::%s): parameter %s expects %s, found %s", mod, name, param_name, want, got);
			return;
		}
	}
	if (!hook_match(h.ret, ret, bound) || bound[0] == NONE) {
		const char *want, *got;
		type_str_pair(h.ret, ret, &want, &got);
		error_at(tok, "signature mismatch for #impl(%s::%s): expected result %s, found %s", mod, name, want, got);
		return;
	}
	if ((hook == std_hooks[H_INDEX] || hook == std_hooks[H_EACH]) &&
			np && TK(params[0]) == TY_PTR && hook_bit(types.v[params[0]].b) == TYPE_BITMUT) {
		error_at(tok, "#impl(%s::%s) must accept a read-only receiver: use [m] with *m %s, or use #impl(%s::%s_mut)",
			mod, name, type_str(bound[0]), mod, name);
		return;
	}
	TypeId t = hook_base(bound[0]);
	if (TK(t) == TY_TPARAM) { error_at(tok, "#impl(%s::%s) needs a nominal target type", mod, name); return; }
	u32 td = types.v[t].decl;
	if ((decls.v[d].flags & DF_PUB) && m != cur_mod && (td == NONE || decls.v[td].mod != cur_mod)) {
		error_at(tok, "a public #impl(%s::%s) belongs in the hook or type's module; a local implementation is private", mod, name);
		return;
	}
	u32 g = hook_group(hook, t);
	if (g == NONE) { g = hook_groups++; mtab_put(0x80000000u | hook, hook_nominal(t), g); }
	if (module_lookup(0x40000000u | g, cur_mod) != NONE) {
		error_at(tok, "duplicate #impl(%s::%s) for %s", mod, name, type_str(t)); return;
	}
	mtab_put(0x40000000u | g, cur_mod, d);
	decls.v[d].aux2 = hook_params.n;
	u32 ntp = extra.v[decl_tparams(hook, NULL)];
	for (u32 i = 0; i < ntp; i++) vpush(hook_params, bound[i]);
	if ((cur_mod != 0 || !check_need_main) && (decls.v[d].flags & DF_PRIVOP) && !mods.v[cur_mod].quiet_lints &&
			td != NONE && decls.v[td].mod == cur_mod && (decls.v[td].flags & DF_PUB))
		warn_at(tok, "%s is pub and its #impl(%s::%s) is private: write pub #impl(%s::%s)", type_str(t), mod, name, mod, name);
}

static void resolve_hooks(u32 nd) {
	memset(std_hooks, 0xff, sizeof std_hooks);
	for (u32 d = 0; d < nd; d++) if (is_hook_decl(d)) {
		register_hook(d);
		u32 m = decls.v[d].mod;
		for (unsigned k = 0; k < H_COUNT; k++) {
			int owner = k < H_FMT ? m == prelude_op_mod : k == H_FMT ? m == prelude_core_mod :
				mods.v[m].is_std && mods.v[m].std_name == intern_c(k == H_ITER ? "iterator" : "json");
			if (owner && decls.v[d].name == intern_c(hook_names[k])) std_hooks[k] = d;
		}
	}
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && NX(decls.v[d].node) == FN_IMPL) register_impl(d);
}
