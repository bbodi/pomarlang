/* The checker: declarations, types, the single walk over each function body with
 * the ownership state, and the side tables the code generator reads. */
#include "sema.h"
#include "load.h"
#include <dirent.h>

u32 *node_type, *node_ref, *node_conv, *node_cfl, *node_aux;
static u32 tables_n;
u32 main_decl = NONE;
u32 main_err_op = NONE;
int check_need_main = 1;
int test_build;
VecU32 test_decls;   /* the test_ fns of the _test files, in source order */
u32 prelude_mod = NONE, prelude_array_mod = NONE, prelude_map_mod = NONE, prelude_string_mod = NONE, prelude_core_mod = NONE;
VecU32 fn_order;
VecU32 spawn_types;
VecU32 static_order;
u8 *static_guard;
u8 *static_dead;
u8 *fn_noinline;

void sema_tables_grow(void) {
	if (tables_n >= nodes.n) return;
	u32 n = nodes.n + 1024;
	node_type = xrealloc(node_type, n * 4); node_ref = xrealloc(node_ref, n * 4);
	node_conv = xrealloc(node_conv, n * 4); node_cfl = xrealloc(node_cfl, n * 4); node_aux = xrealloc(node_aux, n * 4);
	for (u32 i = tables_n; i < n; i++) { node_type[i] = T_BAD_ID; node_ref[i] = NONE; node_conv[i] = NONE; node_cfl[i] = 0; node_aux[i] = NONE; }
	tables_n = n;
}

const char *bi_names[] = {
	"", "push", "pop", "len", "cap", "clear", "at", "at_mut", "get", "swap_remove", "slice",
	"last", "free", "drain", "resize", "insert_at", "remove_at",
	"put", "has", "remove", "get_ptr",
	"eq", "starts_with", "ends_with", "find", "push_str", "as_str", "write", "parse_int", "parse_float",
	"trim", "#str_as_bytes",
	"print", "println", "eprintln", "fmt", "panic", "assert", "clone", "forget",
	"some", "none", "ok", "err", "#replace", "take", "move_out",   /* #replace: mem::replace, like move_out */
	"min", "max", "abs", "clamp",
	"sqrt", "sin", "cos", "tan", "atan2", "floor", "ceil", "round", "pow", "exp", "log",
	"asin", "acos", "atan", "log2", "hypot", "fmod", "sort", "sort_by",
	"wrapping_add", "wrapping_sub", "wrapping_mul", "popcount", "ctz", "clz",
	"each", "each_indexed", "range", "split_byte",
	"#with_cap", "#with_len", "#ptr", "#from_ptr", "#as_bytes", "#as_bytes_mut", "#size",   /* not identifiers: only a #builtin fn declaration reaches them */
	"#pool_make", "#pool_insert", "#pool_remove", "#pool_has", "#pool_len", "#pool_cap", "#pool_clear", "#pool_slot",
	"#pool_eq", "#pool_index", "#pool_index_mut", "#pool_each", "#pool_each_mut", "#pool_free",
	"mem::at", "mem::alloc", "mem::alloc_zeroed", "mem::write", "mem::copy", "mem::is_null",
	"mem::used", "mem::peak", "mem::allocs", "mem::depth", "mem::depth_of",
	"#web_run",
	"#thread_spawn", "#thread_join", "#chan_make", "#chan_send", "#chan_recv", "#chan_try_recv", "#chan_close", "#chan_len", "#chan_each",
	"#build_flag",
};
static StrId bi_ids[BI_COUNT];
static StrId S_op_from_json, S_op_to_json;
static StrId bi_mem_ns;   /* the name mem, for mem::at, mem::move_out and the rest */

/* the builtin a mem:: name stands for, or 0 */
static int mem_builtin(StrId name) {
	const char *s = str_of(name);
	if (!strcmp(s, "move_out")) return BI_MOVE_OUT;
	if (!strcmp(s, "replace")) return BI_REPLACE;
	for (int b = BI_MEM_AT; b <= BI_MEM_DEPTH_OF; b++) if (!strcmp(s, bi_names[b] + 5)) return b;
	return 0;
}
/* the builtins whose call carries #unsafe */
static int bi_is_marked(int b) {
	return b == BI_FROM_PTR || b == BI_FORGET || b == BI_MOVE_OUT || b == BI_MEM_AT || b == BI_MEM_ALLOC || b == BI_MEM_ALLOC_ZEROED || b == BI_MEM_WRITE || b == BI_MEM_COPY;
}

/* ---- module scope: (module, name) -> decl ---- */
static u64 *mtab_k; static u32 *mtab_v; static u32 mtab_cap, mtab_n;
static u32 mhash(u64 k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; return (u32)k; }
static void mtab_put(u32 mod, StrId name, u32 decl) {
	/* at most 1/4 full: most lookups miss (local module, then the prelude ones), and misses near 1/2 probe long runs */
	if ((mtab_n + 1) * 4 >= mtab_cap) {
		u32 nc = mtab_cap ? mtab_cap * 2 : 1024;
		u64 *nk = xrealloc(NULL, nc * 8); u32 *nv = xrealloc(NULL, nc * 4);
		memset(nv, 0xff, nc * 4);
		for (u32 i = 0; i < mtab_cap; i++) if (mtab_v[i] != NONE) {
			u32 h = mhash(mtab_k[i]) & (nc - 1);
			while (nv[h] != NONE) h = (h + 1) & (nc - 1);
			nk[h] = mtab_k[i]; nv[h] = mtab_v[i];
		}
		free(mtab_k); free(mtab_v); mtab_k = nk; mtab_v = nv; mtab_cap = nc;
	}
	u64 k = ((u64)mod << 32) | name;
	u32 h = mhash(k) & (mtab_cap - 1);
	while (mtab_v[h] != NONE) { if (mtab_k[h] == k) { mtab_v[h] = decl; return; } h = (h + 1) & (mtab_cap - 1); }
	mtab_k[h] = k; mtab_v[h] = decl; mtab_n++;
}
int module_lookup(u32 mod, StrId name) {
	if (!mtab_cap) return -1;
	u64 k = ((u64)mod << 32) | name;
	u32 h = mhash(k) & (mtab_cap - 1);
	while (mtab_v[h] != NONE) { if (mtab_k[h] == k) return (int)mtab_v[h]; h = (h + 1) & (mtab_cap - 1); }
	return -1;
}

/* op_add and the other operator functions are the one place a module may declare a name twice: one
   per type, told apart by the first parameter's type. They sit in the module table under
   "op_add@Vec3", a key both the declaration (from its parameter's spelling) and a lookup (from the
   operand's type) build the same way. */
static int is_op_name(StrId name) { const char *s = str_of(name); return s[0] == 'o' && s[1] == 'p' && s[2] == '_'; }
static StrId op_key(StrId name, StrId tyname) {
	if (tyname == NONE) return name;
	char buf[300];
	snprintf(buf, sizeof buf, "%s@%s", str_of(name), str_of(tyname));
	return intern_c(buf);
}
/* the name a type's operator functions are keyed by: the declared name, or the builtin's */
static StrId type_nominal(TypeId t) {
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	switch (types.v[t].kind) {
	case TY_STR: return intern_c("Str");
	case TY_STRING: return intern_c("String");
	case TY_HANDLE: return intern_c("Handle");
	case TY_POOL: return intern_c("Pool");
	case TY_ARRAY: return intern_c("Array");
	case TY_SLICE: return intern_c("Slice");
	case TY_MAP: return intern_c("Map");
	case TY_OPT: return intern_c("Maybe");
	default: return types.v[t].name;
	}
}
/* The key of an op_ declaration: first parameter, or a JSON decoder's success type. */
static StrId op_decl_key(u32 fn_node, StrId name) {
	u32 rec = NA(fn_node);
	u32 tn;
	/* Decoders are selected by the value they return, not their JSON input. */
	if (name == S_op_from_json) {
		if (extra.v[rec + 1] == 2)
			error_at(NT(fn_node), "op_from_json no longer takes an output pointer: return T or json::Mismatch from op_from_json(v: *json::Value)");
		tn = extra.v[rec + 2];
		if (tn == NONE) return name;
		if (NK(tn) == N_TY_RESULT) tn = NA(tn);
	} else {
		if (extra.v[rec + 1] == 0) return name;
		tn = NA(extra.v[extra.v[rec]]);
	}
	while (NK(tn) == N_TY_PTR) tn = NA(tn);
	if (NK(tn) == N_TY_NUM) return op_key(name, types.v[num_type_of_kw(NX(tn))].name);   /* i64 and int are one type */
	if (NK(tn) == N_TY_OPT) return op_key(name, intern_c("Maybe"));
	if (NK(tn) != N_TY_NAME) return name;
	return op_key(name, extra.v[NB(tn) + 1]);
}

static u32 new_decl(int kind, u32 mod, StrId name, u32 node, u32 tok) {
	Decl d = {0};
	d.kind = (u8)kind; d.mod = (u16)mod; d.name = name; d.node = node; d.type = T_BAD_ID; d.aux = NONE; d.aux2 = 0; d.vdepth = 0; d.tok = tok;
	vpush(decls, d);
	return decls.n - 1;
}

/* ---- names ---- */
static StrId S_Maybe, S_Str, S_String, S_Array, S_Slice, S_Map, S_Result, S_Nothing, S_Never, S_SourceLoc, S_value, S_none,
	S_main, S_ptr, S_len, S_cap, S_file, S_line, S_str, S_array, S_map, S_string, S_core;   /* the prelude's qualifiers */
static u32 cur_mod;
static u32 next_error_tag = 1;

static int is_builtin_type_name(StrId s) {
	return s == S_Maybe || s == S_Str || s == S_String || s == S_Array || s == S_Slice || s == S_Map || s == S_Result || s == S_Nothing || s == S_Never || s == S_SourceLoc;
}

/* use: the pub names of an imported module, visible bare. A top-level use belongs to its module (all its
   files), a use in a block to the rest of that block. Lookups try the uses only where they would otherwise fail, and only when
   some file has a use (parsed_use). */
typedef struct { u32 owner, target, tok; } ModUse;
static VEC(ModUse) mod_uses;
static u8 *mod_has_use;       /* per module: it has a top-level use */
static u32 block_uses;        /* use statements met in the function being checked */
static u32 use_floor;         /* block uses below this locals index belong to the function an instantiation interrupted */
#define COLD __attribute__((cold, noinline))
static COLD int use_lookup(u32 mod, StrId name, u32 tok);
enum { NEAR_VALUE, NEAR_FN, NEAR_TYPE, NEAR_MODULE, NEAR_CTOR /* Type.f: a fn of the type's module only */ };
static COLD const char *did_you_mean(StrId name, int kind, u32 mod);

/* the module a qualifier names: an import alias of this module, else str, array, map, string
   or core, the prelude, which needs no import; NONE for neither */
static u32 qual_module(u32 mod, StrId name) {
	int d = module_lookup(mod, name);
	if (d >= 0) return decls.v[d].kind == D_IMPORT ? decls.v[d].aux : NONE;
	if (name == S_str) return prelude_mod;
	if (name == S_array) return prelude_array_mod;
	if (name == S_map) return prelude_map_mod;
	if (name == S_string) return prelude_string_mod;
	if (name == S_core) return prelude_core_mod;
	return NONE;
}

static u32 lookup_import(u32 mod, StrId name, u32 tok) {
	u32 m = qual_module(mod, name);
	if (m == NONE) {
		for (u32 d = 0; d < decls.n; d++)   /* import "scenes/scene" as sc, then scene::new() */
			if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == mod && mods.v[decls.v[d].aux].name == name) {
				error_at(tok, "%s is imported as %s: write %s::", str_of(name), str_of(decls.v[d].name), str_of(decls.v[d].name));
				return m;
			}
		char path[8192]; snprintf(path, sizeof path, "%s/%s.pmr", std_dir, str_of(name));
		u32 len; char *src = read_file(path, &len);
		if (src) { free(src); error_at(tok, "%s is not imported: write import \"std/%s\"", str_of(name), str_of(name)); }
		else error_at(tok, "%s is not an imported module%s", str_of(name), did_you_mean(name, NEAR_MODULE, mod));
	}
	return m;
}

/* a module as the current module names it: its import alias, or for the prelude,
   which nobody imports, the name of its std file */
static const char *mod_shown(u32 m) {
	for (u32 d = 0; d < decls.n; d++)
		if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == cur_mod && decls.v[d].aux == m) return str_of(decls.v[d].name);
	if (m == prelude_mod) return "str";
	if (m == prelude_array_mod) return "array";
	if (m == prelude_map_mod) return "map";
	if (m == prelude_string_mod) return "string";
	if (m == prelude_core_mod) return "core";
	return str_of(mods.v[m].name);
}

/* Suggestions never load/parse another module into the live compilation. This tiny
   scanner only recognizes public function declarations, skipping comments and strings. */
static COLD int source_has_public_fn(const char *s, const char *name, TypeId receiver) {
	int pub = 0, fn = 0, depth = 0;
	while (*s) {
		if (s[0] == '/' && s[1] == '/') { while (*s && *s != '\n') s++; continue; }
		if (*s == '"' || *s == '\'') {
			char q = *s++;
			if (q == '"' && s[0] == '"' && s[1] == '"') {
				s += 2; while (*s && !(s[0] == '"' && s[1] == '"' && s[2] == '"')) s++;
				if (*s) s += 3;
			} else { while (*s && *s != q) { if (*s == '\\' && s[1]) s++; s++; } if (*s) s++; }
			continue;
		}
		if (*s == '{') depth++;
		if (*s == '}' && depth) depth--;
		if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_') {
			const char *a = s++;
			while ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_') s++;
			size_t n = (size_t)(s - a);
			if (!depth) {
				if (fn) {
					if (pub && strlen(name) == n && !memcmp(a, name, n)) {
						if (receiver == NONE) return 1;
						/* A std dot suggestion must at least name the receiver's type.
						   Do not recommend http::bytes(Response) for a String.bytes(). */
						const char *p = s;
						while (*p && *p != '(') p++;
						while (*p && *p != ':' && *p != ',' && *p != ')') p++;
						if (*p == ':') {
							p++; while (*p == ' ' || *p == '\t' || *p == '*') p++;
							if (!strncmp(p, "mut ", 4)) p += 4;
							if (!strncmp(p, "own ", 4)) p += 4;
							const char *want = type_str(receiver); size_t wl = strcspn(want, "(");
							if (!strncmp(p, want, wl) && !(p[wl] == '_' || (p[wl] >= 'a' && p[wl] <= 'z') || (p[wl] >= 'A' && p[wl] <= 'Z'))) return 1;
							if (types.v[receiver].kind == TY_STRING && !strncmp(p, "Str", 3) && (p[3] == ')' || p[3] == ',' || p[3] == ' ')) return 1;
						}
					}
					fn = pub = 0;
				}
				else if (n == 3 && !memcmp(a, "pub", 3)) pub = 1;
				else if (n == 2 && !memcmp(a, "fn", 2)) fn = 1;
				else if (!(n == 6 && !memcmp(a, "unsafe", 6)) && !(n == 7 && !memcmp(a, "builtin", 7))) pub = 0;
			}
			continue;
		}
		s++;
	}
	return 0;
}

static int prelude_fn(StrId name);
static COLD int prelude_or_own(StrId name, int own, u32 tok);
static int is_prelude_mod(u32 m) { return m == prelude_mod || m == prelude_array_mod || m == prelude_map_mod || m == prelude_string_mod || m == prelude_core_mod; }
static int prelude_by_arg(StrId name, int d);
static COLD int prelude_or_use(StrId name, int d);

/* Cold path, imported names first, then at most three std alternatives in stable
   alphabetical order. No persistent cache: library clients can change std/overlays. */
static COLD const char *module_function_hint(StrId name, TypeId receiver) {
	static char out[2048]; out[0] = 0;
	const char *nm = str_of(name);
	int dot = receiver != NONE;
	for (u32 d = 0; d < decls.n; d++) if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == cur_mod) {
		int f = module_lookup(decls.v[d].aux, name);
		if (f >= 0 && (decls.v[f].kind == D_FN || decls.v[f].kind == D_EXTERN) && (decls.v[f].flags & DF_PUB)) {
			if (dot && !(decls.v[f].flags & DF_BUILTIN)) {   /* a #builtin fn has no Sig to read a parameter from */
				if (decls.v[f].flags & DF_GENERIC) continue;
				Sig *sig = &sigs.v[decls.v[f].aux];
				if (!sig->np) continue;
				TypeId pt = sparams.v[sig->pstart].type;
				if (types.v[pt].kind == TY_PTR) pt = types.v[pt].a;
				if (pt != receiver && !(pt == T_STR_ID && types.v[receiver].kind == TY_STRING)) continue;
			}
			snprintf(out, sizeof out, "; write %s::%s(%s)", str_of(decls.v[d].name), nm, dot ? "receiver, ..." : "..."); return out;
		}
	}
	DIR *dir = opendir(std_dir); if (!dir) return out;
	char found[3][256]; int nf = 0, prelude = 0;
	struct dirent *e;
	while ((e = readdir(dir))) {
		size_t len = strlen(e->d_name);
		if (len < 5 || len >= 256 || strcmp(e->d_name + len - 4, ".pmr")) continue;
		/* Platform files belong to their base module; inspect only the selected platform. */
		size_t base; const char *os = os_suffix(e->d_name, len - 4, &base);
		if (os && !os_matches(os)) continue;
		char module[256]; size_t ml = os ? base : len - 4;
		memcpy(module, e->d_name, ml); module[ml] = 0;
		char path[8192]; snprintf(path, sizeof path, "%s/%s", std_dir, e->d_name);
		u32 sl; char *src = read_file(path, &sl); if (!src) continue;
		int has = source_has_public_fn(src, nm, receiver); free(src); if (!has) continue;
		/* the prelude's functions need no import: reaching here, the name is one called on a value */
		if (!strcmp(module, "str") || !strcmp(module, "core") || !strcmp(module, "array") || !strcmp(module, "map") || !strcmp(module, "string")) { prelude = 1; continue; }
		int pos = 0; while (pos < nf && strcmp(found[pos], module) < 0) pos++;
		if (pos < nf && !strcmp(found[pos], module)) continue;
		if (pos >= 3) continue;
		if (nf < 3) nf++;
		for (int i = nf - 1; i > pos; i--) strcpy(found[i], found[i - 1]);
		strcpy(found[pos], module);
	}
	closedir(dir);
	size_t at = 0;
	for (int i = 0; i < nf; i++) {
		/* A colliding local module name needs an explicit fresh alias. */
		char alias[280]; snprintf(alias, sizeof alias, "%.255s", found[i]);
		int d = module_lookup(cur_mod, intern_c(alias));
		if (d >= 0) snprintf(alias, sizeof alias, "%.255s_std", found[i]);
		int written = snprintf(out + at, sizeof out - at, "%simport \"std/%s\"%s%s and write %s::%s(%s)",
			i ? "; or " : "; ", found[i], d >= 0 ? " as " : "", d >= 0 ? alias : "", alias, nm, dot ? "receiver, ..." : "...");
		if (written < 0 || (size_t)written >= sizeof out - at) break;
		at += (size_t)written;
	}
	if (!nf && prelude && !dot) snprintf(out, sizeof out, "; %s is called on a value: x.%s(...)", nm, nm);
	return out;
}

/* A name from another module must be pub. */
static int visible(u32 d, u32 tok) {
	if (decls.v[d].mod != cur_mod && !(decls.v[d].flags & DF_PUB)) {
		error_at(tok, "%s is private to module %s", str_of(decls.v[d].name), mod_shown(decls.v[d].mod));
		return 0;
	}
	return 1;
}

static TypeId resolve_type(u32 n);

/* ======================================================================
 * Generics: type parameters resolve through an environment; generic types
 * and functions are instantiated per list of type arguments, each once.
 * ====================================================================== */
typedef struct { StrId names[16]; TypeId types[16]; u32 n; } TEnv;
static TEnv tenv;
static TypeId generic_hint = NONE;   /* an instance a bare generic name may stand for */

/* binds the type parameters of record prec ([n, StrId...]) to args */
static void tenv_set(u32 prec, const TypeId *args) {
	tenv.n = extra.v[prec] > 16 ? 16 : extra.v[prec];
	for (u32 i = 0; i < tenv.n; i++) { tenv.names[i] = extra.v[prec + 1 + i]; tenv.types[i] = args[i]; }
}
static u32 decl_tparams(u32 d, u32 *first_tok) {
	u32 rec, ft;
	if (!generic_params(decls.v[d].node, &rec, &ft)) return NONE;
	if (first_tok) *first_tok = ft;
	return rec;
}

typedef struct { u32 decl; u32 n; TypeId args[16]; u32 result; u32 tok; u32 site; } Inst;   /* site: the user code this instance serves, through std instances */
static VEC(Inst) type_insts;
static VEC(Inst) fn_insts;
static VecU32 pending_insts;
static u32 inst_ctx = NONE;   /* index of the instance being checked, for error notes (an index: the vectors grow meanwhile) */
static int inst_ctx_type;     /* inst_ctx is in type_insts, not fn_insts: a generic struct's fields are being resolved */

static Inst *inst_find(void *vv, u32 d, const TypeId *args, u32 n) {
	VEC(Inst) *v = vv;
	for (u32 i = 0; i < v->n; i++) {
		Inst *x = &v->v[i];
		if (x->decl != d || x->n != n) continue;
		int same = 1;
		for (u32 k = 0; k < n && same; k++) same = x->args[k] == args[k];
		if (same) return x;
	}
	return NULL;
}

static void fill_type(u32 d, TypeId t);

static TypeId instantiate_type(u32 d, const TypeId *args, u32 n, u32 tok) {
	if (d == array_decl || d == slice_decl || d == map_decl || d == pool_decl || d == handle_decl || d == thread_decl || d == channel_decl) {
		/* Array(T), Map(K, V), Pool(T), Handle(T), Thread(R) and Channel(T) are the builtin types: never instantiated, the declaration is only theirs */
		TypeId bt = d == array_decl ? type_array(args[0]) : d == slice_decl ? type_slice(args[0]) : d == map_decl ? type_map(args[0], args[1]) : d == pool_decl ? type_pool(args[0])
			: d == thread_decl ? type_thread(args[0]) : d == channel_decl ? type_channel(args[0]) : type_handle(args[0]);
		type_seed_fields(bt);
		return bt;
	}
	Inst *have = inst_find(&type_insts, d, args, n);
	if (have) return have->result;
	if (type_insts.n > 20000) { error_at(tok, "too many instances of generic types: a type that instantiates itself with growing arguments?"); return T_BAD_ID; }
	u32 node = decls.v[d].node;
	int tk = NK(node) == N_UNION ? TY_UNION : TY_STRUCT;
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
	TEnv save = tenv; TypeId save_hint = generic_hint;
	u32 save_ctx = inst_ctx; int save_ctx_type = inst_ctx_type;
	tenv_set(decl_tparams(d, NULL), args);
	generic_hint = NONE;
	inst_ctx = type_insts.n - 1; inst_ctx_type = 1;   /* a bad field type says which instance */
	fill_type(d, t);
	inst_ctx = save_ctx; inst_ctx_type = save_ctx_type;
	tenv = save; generic_hint = save_hint;
	return t;
}

/* Camel path, maybe qualified: a type, or a variant of an enum. */
static TypeId resolve_type_name(u32 n, int allow_variant);
/* a type name module mod lacks: a use's, else an error. A use's makes the node qualified, as if written so */
static COLD TypeId type_name_missing(u32 n, int allow_variant, u32 mod) {
	StrId first = extra.v[NB(n) + 1];
	u32 tok = NT(n);
	int d;
	if (NA(n) == NONE && parsed_use && (d = use_lookup(cur_mod, first, tok)) >= 0 && decls.v[d].kind == D_TYPE) {
		nodes.v[n].a = intern_c(mod_shown(decls.v[d].mod));
		return resolve_type_name(n, allow_variant);
	}
	/* the prelude's pub types, Writer, the formatters and Cut, need no module name */
	if (NA(n) == NONE) {
		u32 pre[] = {prelude_string_mod, prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod};
		for (u32 i = 0; i < 5; i++) {
			if (pre[i] >= mods.n || mod == pre[i]) continue;
			if ((d = module_lookup(pre[i], first)) >= 0 && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_PUB)) {
				nodes.v[n].a = intern_c(mod_shown(pre[i]));
				return resolve_type_name(n, allow_variant);
			}
		}
	}
	/* a bare variant name: point at its enum */
	for (u32 d2 = 0; d2 < decls.n; d2++) {
		if (decls.v[d2].kind != D_TYPE || decls.v[d2].mod != mod || types.v[decls.v[d2].type].kind != TY_UNION) continue;
		if (tfield_type(decls.v[d2].type, first, NULL, NULL) != NONE) {
			error_at(tok, "%s is not a type, write %s.%s", str_of(first), str_of(decls.v[d2].name), str_of(first));
			return T_BAD_ID;
		}
	}
	const char *nm = str_of(first);
	if (NA(n) == NONE && (!strcmp(nm, "Vec") || !strcmp(nm, "List"))) error_at(tok, "unknown type %s: write Array(T)", nm);
	else if (NA(n) == NONE && !strcmp(nm, "HashMap")) error_at(tok, "unknown type HashMap: write Map(K, V)");
	else if (NA(n) == NONE && !strcmp(nm, "Option")) error_at(tok, "unknown type Option: write ?T or Maybe(T)");
	else if (NA(n) == NONE && !strcmp(nm, "Some")) error_at(tok, "there is no Some constructor: write some(value)");
	else if (NA(n) == NONE && !strcmp(nm, "None")) error_at(tok, "there is no None value: write none");
	else error_at(tok, "unknown type %s%s", nm, did_you_mean(first, NEAR_TYPE, mod));
	return T_BAD_ID;
}
/* While the type declarations are filled no layout is final: laying out a struct now would freeze it
   before its fields are there. The own checks of Slice and Map keys wait here until every type is filled. */
static int filling_types;
typedef struct { TypeId t; u32 tok; int map_key; } OwnCheck;
static VEC(OwnCheck) own_checks;
static void check_not_own(TypeId t, u32 tok, int map_key) {
	if (filling_types) { OwnCheck c = {t, tok, map_key}; vpush(own_checks, c); return; }
	if (!type_is_own(t)) return;
	if (map_key) error_at(tok, "Map keys must be plain");
	else error_at(tok, "no slice of own elements: Slice(%s)", type_str(t));
}

static TypeId resolve_type_name(u32 n, int allow_variant) {
	u32 rec = NB(n);
	u32 nn = extra.v[rec];
	StrId first = extra.v[rec + 1];
	u32 na = extra.v[rec + 1 + nn];
	u32 args[8];
	for (u32 i = 0; i < na && i < 8; i++) args[i] = extra.v[rec + 2 + nn + i];
	u32 tok = NT(n);
	TypeId t = NONE;
	u32 mod = cur_mod;
	if (NA(n) == NONE) for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		/* a type parameter */
		if (na) error_at(tok, "%s is a type parameter and takes no type arguments", str_of(first));
		if (nn > 1) error_at(tok, "%s is a type parameter, it has no nested types", str_of(first));
		return tenv.types[k];
	}
	if (NA(n) != NONE) {
		mod = lookup_import(cur_mod, NA(n), tok);
		if (mod == NONE) return T_BAD_ID;
	}
	int d = module_lookup(mod, first);
	if (d >= 0 && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_GENERIC)) {
		if (mod != cur_mod) visible((u32)d, tok);
		u32 prec = decl_tparams((u32)d, NULL);
		u32 np = extra.v[prec];
		TypeId hint = generic_hint;
		if (hint != NONE && (types.v[hint].flags & TF_VARIANT)) hint = types.v[hint].a;
		if (na == 0) {
			if (hint != NONE && types.v[hint].decl == (u32)d && types.v[hint].targs != NONE) t = hint;
			else { error_at(tok, "%s needs its type arguments: %s(...)", str_of(first), str_of(first)); return T_BAD_ID; }
		} else if (na != np) { error_at(tok, "%s takes %u type argument%s", str_of(first), np, np == 1 ? "" : "s"); return T_BAD_ID; }
		else {
			TypeId targ[16];
			for (u32 k = 0; k < na && k < 16; k++) targ[k] = resolve_type(args[k]);
			u32 save_mod = cur_mod; cur_mod = decls.v[d].mod;
			t = instantiate_type((u32)d, targ, na, tok);
			cur_mod = save_mod;
		}
	} else if (d >= 0 && decls.v[d].kind == D_TYPE) {
		if (mod != cur_mod) visible((u32)d, tok);
		t = decls.v[d].type;
		if (na) error_at(tok, "%s takes no type arguments", str_of(first));
	} else if (NA(n) == NONE && is_builtin_type_name(first)) {
		if (first == S_Str) t = T_STR_ID;
		else if (first == S_String) t = T_STRING_ID;
		else if (first == S_Nothing) t = T_NOTHING_ID;
		else if (first == S_Never) t = T_NEVER_ID;
		else if (first == S_SourceLoc) t = T_SOURCELOC;
		else if (first == S_Array) {
			if (na != 1) { error_at(tok, "Array takes one type: Array(T)"); return T_BAD_ID; }
			t = type_array(resolve_type(args[0]));
		} else if (first == S_Slice) {
			if (na != 1) { error_at(tok, "Slice takes one type: Slice(T)"); return T_BAD_ID; }
			TypeId e = resolve_type(args[0]);
			check_not_own(e, tok, 0);
			t = type_slice(e);
			type_seed_fields(t);
		} else if (first == S_Map) {
			if (na != 2) { error_at(tok, "Map takes two types: Map(K, V)"); return T_BAD_ID; }
			TypeId k = resolve_type(args[0]);
			t = type_map(k, resolve_type(args[1]));
			check_not_own(k, tok, 1);
		} else if (first == S_Maybe) {
			/* ?T is sugar for Maybe(T): both are the same type */
			if (na != 1) { error_at(tok, "Maybe takes one type: Maybe(T)"); return T_BAD_ID; }
			t = type_opt(resolve_type(args[0]));
		} else if (first == S_Result) {
			if (na != 2) { error_at(tok, "Result takes two types: Result(T, E)"); return T_BAD_ID; }
			TypeId e = resolve_type(args[1]);
			if (types.v[e].kind != TY_ERRSET && !(types.v[e].flags & TF_ERROR)) error_at(tok, "the error type of a Result must be an error or an error set, not %s", type_str(e));
			t = type_result(resolve_type(args[0]), e);
		}
		if ((first == S_Str || first == S_String || first == S_Nothing || first == S_Never) && na) error_at(tok, "%s takes no type arguments", str_of(first));
	} else return type_name_missing(n, allow_variant, mod);
	for (u32 i = 1; i < nn; i++) {
		StrId vn = extra.v[rec + 1 + i];
		Type *ty = &types.v[t];
		if (ty->kind == TY_UNION && allow_variant) {
			TypeId v = tfield_type(t, vn, NULL, NULL);
			if (v == NONE) { error_at(tok, "%s has no variant %s", type_str(t), str_of(vn)); return T_BAD_ID; }
			t = v;
		} else if (ty->kind == TY_ERRSET && allow_variant && tfield_type(t, vn, NULL, NULL) != NONE) {
			error_at(tok, "%s is a member of the set %s: write if e as %s", str_of(vn), type_str(t), str_of(vn)); return T_BAD_ID;
		} else { error_at(tok, "%s has no nested type %s", type_str(t), str_of(vn)); return T_BAD_ID; }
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
		int d = (int)node_ref[n];
		if (node_ref[n] == NONE) {
			u32 dm = m;
			if (NK(n) == N_QUAL && (dm = qual_module(m, NA(n))) == NONE) return -1;
			StrId name = NK(n) == N_QUAL ? NB(n) : NA(n);
			d = module_lookup(dm, name);
			if (d < 0 && parsed_use) d = NK(n) == N_IDENT ? use_lookup(m, name, NONE) : -1;
		}
		if (d < 0 || decls.v[d].kind != D_STATIC || (NF(decls.v[d].node) & F_MUT)) return -1;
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

/* A compile-time integer: a literal, an ALL_CAPS constant (a non-mut static whose initializer is one, here
   or in module m's imports), or those joined by + - * / % << >> & | ^ and unary -. Returns 0 when n is not
   one, with *bad at the offending node. */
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
		int d = module_lookup(dm, name);
		if (d < 0 && parsed_use) d = NK(n) == N_IDENT ? use_lookup(m, name, NONE) : -1;
		if (d < 0 || decls.v[d].kind != D_STATIC || (NF(decls.v[d].node) & F_MUT)) return 0;
		if (depth == 0) visible((u32)d, NT(n));
		return const_int(decls.v[d].mod, NA(decls.v[d].node), depth + 1, out, bad);
	}
	case N_IF: {   /* if build::WASM then 1024 else 65536 */
		u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
		int c = const_bool(m, NA(n), depth);
		if (c < 0 || els == NONE) return 0;
		return const_int(m, c ? then : els, depth, out, bad);
	}
	case N_UN: {
		i64 v;
		if (NX(n) != T_MINUS || !const_int(m, NA(n), depth, &v, bad)) return 0;
		*out = -v;
		return 1;
	}
	case N_BIN: {
		i64 a, b, r = 0;
		if (!const_int(m, NA(n), depth, &a, bad) || !const_int(m, NB(n), depth, &b, bad)) return 0;
		*bad = n;
		switch (NX(n)) {
		case T_PLUS: if (__builtin_add_overflow(a, b, &r)) return 0; break;
		case T_MINUS: if (__builtin_sub_overflow(a, b, &r)) return 0; break;
		case T_STAR: if (__builtin_mul_overflow(a, b, &r)) return 0; break;
		case T_SLASH: if (b == 0) return 0; r = a / b; break;
		case T_PERCENT: if (b == 0) return 0; r = a % b; break;
		case T_SHL: if (b < 0 || b > 62) return 0; r = a * ((i64)1 << b); break;
		case T_SHR: if (b < 0 || b > 63) return 0; r = a >> b; break;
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

/* the value of a fixed array's length: a const_int; -1 after an error */
static i64 fixed_len(u32 m, u32 n) {
	i64 v; u32 bad;
	if (!const_int(m, n, 0, &v, &bad)) {
		if ((NK(bad) == N_IDENT || NK(bad) == N_QUAL) && NK(n) == NK(bad)) error_at(NT(bad), "%s is not an integer constant", str_of(NK(bad) == N_QUAL ? NB(bad) : NA(bad)));
		else error_at(NT(bad), "the length of a fixed array is an integer literal or an ALL_CAPS constant (a global let made of those)");
		return -1;
	}
	if (v > 0x7fffffffll) { error_at(NT(n), "the length %lld is too large", (long long)v); return -1; }
	if (v < 0) { error_at(NT(n), "a fixed array needs a length greater than 0"); return -1; }
	return v;
}

/* *fn types are structural: one TypeId per parameter list and result, so equal spellings are one type */
static VecU32 fnptr_types;
static TypeId fnptr_intern(u32 np, const TypeId *pt, const u8 *own, TypeId ret) {
	for (u32 i = 0; i < fnptr_types.n; i++) {
		TypeId t = fnptr_types.v[i];
		Type *ty = &types.v[t];
		if (ty->count != np || ty->b != ret) continue;
		u32 k;
		for (k = 0; k < np; k++) { TField f = tfields.v[ty->fields + k]; if (f.type != pt[k] || f.offset != own[k]) break; }
		if (k == np) return t;
	}
	TypeId t = type_new(TY_FNPTR, NONE);
	types.v[t].fields = tfields.n; types.v[t].count = np;
	for (u32 k = 0; k < np; k++) { TField f = {NONE, pt[k], own[k], NONE, 0}; vpush(tfields, f); }
	types.v[t].b = ret;
	type_layout(t, NONE);
	vpush(fnptr_types, t);
	return t;
}

/* A type declared own struct, enum or error is written `own T` wherever a type is written, and only
   such a type is: a container is own by what it holds, a type parameter may turn out plain. The
   prefix is checked here, in type position only: a constructor File(fd = 1) is a value, own there
   is the hand-over mark. */
static void check_own_prefix(u32 n, TypeId t) {
	int wrote = (NF(n) & F_OWN) != 0;
	if (t == T_BAD_ID || t == NONE) return;
	StrId first = extra.v[NB(n) + 1];
	if (NA(n) == NONE) for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		if (wrote) error_at(NT(n), "%s is a type parameter and may be plain: write %s", str_of(first), str_of(first));
		return;
	}
	Type *ty = &types.v[t];
	if (ty->flags & TF_VARIANT) ty = &types.v[ty->a];
	int need = (ty->flags & TF_DECLOWN) || ty->kind == TY_THREAD;
	if (need == wrote) return;
	if (need) error_at(NT(n), "%s is own, write %s", type_str_bare(t), type_str(t));
	else if (type_is_own(t)) error_at(NT(n), "%s is own by what it holds: write %s", type_str(t), type_str(t));
	else error_at(NT(n), "%s is plain, write %s", type_str(t), type_str(t));
}

/* T or SomeEnum: the error declarations to write, one per variant with its fields, and the set over them */
static COLD void enum_as_error(u32 tok, TypeId e) {
	u32 un = decls.v[types.v[e].decl].node;
	char b[1024]; size_t l = 0;
	const char *en = str_of(types.v[e].name);
	l += snprintf(b + l, sizeof b - l, "%s is an enum; after or comes an error: write", en);
	u32 nv = NB(un) < 6 ? NB(un) : 6;
	for (u32 i = 0; i < nv && l < 800; i++) {
		u32 v = extra.v[NA(un) + i], t = NT(v);
		Module *m = &mods.v[toks.v[t].mod];
		const char *vn = str_of(TOKSTR(t));
		l += snprintf(b + l, sizeof b - l, "%s error %s", i ? "," : "", vn);
		if (NF(v) & F_HASFIELDS) {   /* the { ... } as written */
			u32 a = t + 1, z = a; int depth = 0;
			for (; z < m->tok_end; z++) { int k = toks.v[z].kind; if (k == T_LBRACE) depth++; else if (k == T_RBRACE && --depth == 0) break; }
			u32 from = toks.v[a].off, to = toks.v[z].off + 1;
			if (to > from && to - from < 200) l += snprintf(b + l, sizeof b - l, " %.*s", (int)(to - from), m->src + from);
		} else if (NA(v) != NONE) {   /* Circle: f64 */
			u32 a = t + 2, z = a;
			while (z + 1 < m->tok_end && toks.v[z + 1].kind != T_COMMA && toks.v[z + 1].kind != T_NL && toks.v[z + 1].kind != T_RBRACE) z++;
			u32 from = toks.v[a].off, to = toks.v[z].off + tok_len(z);
			if (to > from && to - from < 200) l += snprintf(b + l, sizeof b - l, " { value: %.*s }", (int)(to - from), m->src + from);
		}
	}
	if (nv < NB(un)) l += snprintf(b + l, sizeof b - l, ", ...");
	if (l < 900) l += snprintf(b + l, sizeof b - l, " and error %s = ", en);
	for (u32 i = 0; i < nv && l < 1000; i++) l += snprintf(b + l, sizeof b - l, "%s%s", i ? " | " : "", str_of(TOKSTR(NT(extra.v[NA(un) + i]))));
	error_at(tok, "%s", b);
}

static TypeId resolve_type(u32 n) {
	switch (NK(n)) {
	case N_TY_RESOLVED: return NA(n);
	case N_TY_NUM: if (NF(n) & F_OWN) error_at(NT(n), "%s is plain, write %s", type_str(num_type_of_kw(NX(n))), type_str(num_type_of_kw(NX(n)))); return num_type_of_kw(NX(n));
	case N_TY_FIXED: {
		i64 len = fixed_len(cur_mod, NB(n));
		TypeId e = resolve_type(NA(n));
		if (len < 0) return T_BAD_ID;
		if (len == 0) { error_at(NT(NB(n)), "a fixed array needs a length greater than 0"); return T_BAD_ID; }
		return type_fixed(e, (u32)len, NT(n));
	}
	case N_TY_PTR: return type_ptr(resolve_type(NA(n)), NF(n) & F_MUT);
	case N_TY_OPT: return type_opt(resolve_type(NA(n)));
	case N_TY_RESULT: {
		TypeId ok = resolve_type(NA(n)), e = resolve_type(NB(n));
		if (types.v[e].kind != TY_ERRSET && !(types.v[e].flags & TF_ERROR) && types.v[e].kind != TY_BAD) {
			/* the declaration to write, its field typed after what was given */
			const char *fld = types.v[e].kind == TY_STR || types.v[e].kind == TY_STRING ? "why" : type_is_num(e) ? "code" : "value";
			if (types.v[e].kind == TY_UNION && types.v[e].decl != NONE) enum_as_error(NT(NB(n)), e);
			else if (types.v[e].kind == TY_NOTHING) error_at(NT(NB(n)), "the right side of or must be an error, not Nothing: declare error Failed and return Failed");
			else error_at(NT(NB(n)), "the right side of or must be an error, not %s: declare error Failed { %s: %s } and return Failed(%s = ...)", type_str(e), fld, type_str(e), fld);
			return type_result(ok, T_BAD_ID);   /* the returns in the body stay quiet */
		}
		return type_result(ok, e);
	}
	case N_TY_NAME: { TypeId t = resolve_type_name(n, 1); check_own_prefix(n, t); return t; }
	case N_TY_ANY: return T_BAD_ID;   /* `...` and #any: the builtin checks that parameter itself */
	case N_TY_ANON: {
		TypeId t = type_new(TY_STRUCT, NONE);
		types.v[t].fields = tfields.n; types.v[t].count = NB(n);
		for (u32 i = 0; i < NB(n); i++) { TField f = {TOKSTR(NT(extra.v[NA(n) + i])), T_BAD_ID, 0, NT(extra.v[NA(n) + i]), 0}; vpush(tfields, f); }
		for (u32 i = 0; i < NB(n); i++) { TypeId fty = resolve_type(NA(extra.v[NA(n) + i])); tfields.v[types.v[t].fields + i].type = fty; }   /* resolve_type may grow tfields */
		/* identical anonymous structs are one type */
		for (TypeId o = T_FIXED_COUNT; o < t; o++) {
			Type *a = &types.v[o], *b = &types.v[t];
			if (a->kind != TY_STRUCT || a->name != NONE || a->count != b->count || (a->flags & TF_VARIANT)) continue;
			int same = 1;
			for (u32 i = 0; i < a->count && same; i++)
				same = tfields.v[a->fields + i].name == tfields.v[b->fields + i].name && tfields.v[a->fields + i].type == tfields.v[b->fields + i].type;
			if (same) { types.n--; return o; }
		}
		if (!filling_types) type_layout(t, NT(n));
		return t;
	}
	case N_TY_FN: {
		u32 rec = NA(n);
		u32 ps = extra.v[rec], np = extra.v[rec + 1], ret = extra.v[rec + 2];
		TypeId pt[64]; u8 own[64];
		if (np > 64) np = 64;
		for (u32 i = 0; i < np; i++) {
			u32 p = extra.v[ps + i];
			pt[i] = resolve_type(NA(p));
			own[i] = (NF(p) & F_OWN) ? 1 : 0;
			if (types.v[pt[i]].kind == TY_BLOCK) { error_at(NT(p), "a *fn cannot take a #block: a function with one is inline and has no address"); pt[i] = T_BAD_ID; }
			if (own[i] && types.v[pt[i]].kind == TY_PTR) error_at(NT(p), "a pointer parameter cannot be own");
		}
		TypeId rty = ret == NONE ? T_NOTHING_ID : resolve_type(ret);
		return fnptr_intern(np, pt, own, rty);
	}
	case N_TY_BLOCK: {
		u32 rec = NA(n);
		u32 ps = extra.v[rec], np = extra.v[rec + 1], ret = extra.v[rec + 2];
		TypeId t = type_new(TY_BLOCK, NONE);
		types.v[t].fields = tfields.n; types.v[t].count = np;
		for (u32 i = 0; i < np; i++) { u32 p = extra.v[ps + i]; TField f = {TOKSTR(NT(p)), T_BAD_ID, (NF(p) & F_OWN) ? 1u : 0u, NT(p), 0}; vpush(tfields, f); }
		for (u32 i = 0; i < np; i++) { TypeId pty = resolve_type(NA(extra.v[ps + i])); tfields.v[types.v[t].fields + i].type = pty; }
		TypeId rty = ret == NONE ? T_NOTHING_ID : resolve_type(ret);
		types.v[t].b = rty;
		types.v[t].flags |= TF_DONE;
		return t;
	}
	}
	error_at(NT(n), "expected a type");
	return T_BAD_ID;
}

/* priv_default: the fields of a struct declaration are private unless marked pub; error and variant fields are public */
static void fill_fields(TypeId t, u32 start, u32 count, int priv_default) {
	types.v[t].fields = tfields.n; types.v[t].count = count;
	for (u32 i = 0; i < count; i++) {
		u32 f = extra.v[start + i];
		for (u32 j = 0; j < i; j++) if (tfields.v[types.v[t].fields + j].name == TOKSTR(NT(f))) error_at(NT(f), "field %s declared twice", str_of(TOKSTR(NT(f))));
		TField tf = {TOKSTR(NT(f)), T_BAD_ID, 0, NT(f), (u8)(priv_default && !(NF(f) & F_PUB))}; vpush(tfields, tf);
	}
	for (u32 i = 0; i < count; i++) { TypeId fty = resolve_type(NA(extra.v[start + i])); tfields.v[types.v[t].fields + i].type = fty; }   /* resolve_type may grow tfields */
}

/* ---- collection ---- */

/* the std files that declare builtins, by name */
enum { SK_NONE, SK_STR, SK_ARRAY, SK_MAP, SK_STRING, SK_CORE, SK_MEM, SK_POOL, SK_WEB, SK_THREAD, SK_BUILD, SK_OTHER };
static int std_kind(u32 mi) {
	if (!mods.v[mi].is_std) return SK_NONE;
	static const char *names[] = {"str", "array", "map", "string", "core", "mem", "pool", "web", "thread", "build"};
	const char *n = str_of(mods.v[mi].std_name);
	for (int i = 0; i < 10; i++) if (!strcmp(n, names[i])) return SK_STR + i;
	return SK_OTHER;
}

/* #builtin struct: no fields, the compiler binds it to its own type and supplies the layout. Only std
   declares them, and only these: Str and String (fixed type ids), Array, Map, Pool and Handle (generic). */
static int bind_builtin_struct(u32 d, u32 n, int sk) {
	StrId name = decls.v[d].name;
	const char *nm = str_of(name);
	u32 grec, gft;
	int generic = generic_params(n, &grec, &gft);
	u32 np = generic ? extra.v[grec] : 0;
	int ok = NK(n) == N_STRUCT;
	if (ok && sk == SK_STR && !strcmp(nm, "Str") && !generic) { decls.v[d].type = T_STR_ID; types.v[T_STR_ID].decl = d; return 1; }
	if (ok && sk == SK_STRING && !strcmp(nm, "String") && !generic) { decls.v[d].type = T_STRING_ID; types.v[T_STRING_ID].decl = d; string_decl = d; return 1; }
	u32 *slot = NULL; int kind = 0;
	if (ok && sk == SK_ARRAY && !strcmp(nm, "Array") && np == 1) { slot = &array_decl; kind = TY_ARRAY; }
	else if (ok && sk == SK_ARRAY && !strcmp(nm, "Slice") && np == 1) { slot = &slice_decl; kind = TY_SLICE; }
	else if (ok && sk == SK_MAP && !strcmp(nm, "Map") && np == 2) { slot = &map_decl; kind = TY_MAP; }
	else if (ok && sk == SK_POOL && !strcmp(nm, "Pool") && np == 1) { slot = &pool_decl; kind = TY_POOL; }
	else if (ok && sk == SK_POOL && !strcmp(nm, "Handle") && np == 1) { slot = &handle_decl; kind = TY_HANDLE; }
	else if (ok && sk == SK_THREAD && !strcmp(nm, "Thread") && np == 1) { slot = &thread_decl; kind = TY_THREAD; }
	else if (ok && sk == SK_THREAD && !strcmp(nm, "Channel") && np == 1) { slot = &channel_decl; kind = TY_CHANNEL; }
	if (!slot) { error_at(NT(n), "the compiler has no builtin type %s%s", nm, generic ? "" : " (or not with these type parameters)"); return 0; }
	*slot = d;
	/* types made before the declaration was known */
	for (u32 t = 0; t < types.n; t++) if (types.v[t].kind == kind && types.v[t].decl == NONE) types.v[t].decl = d;
	return 1;
}

/* the builtin a #builtin fn of this std file stands for, or 0. Names are the table's, except the few
   that are not identifiers there, and the pool's, which share names with Map's and Array's. */
static int builtin_for(int sk, StrId name) {
	const char *nm = str_of(name);
	if (sk == SK_MEM) return mem_builtin(name);
	if (sk == SK_WEB) return !strcmp(nm, "run") ? BI_WEB_RUN : 0;
	if (sk == SK_BUILD) { have_build = 1; return !strcmp(nm, "flag") ? BI_BUILD_FLAG : 0; }   /* std/build is loaded */
	if (sk == SK_THREAD) {
		static const struct { const char *n; int bi; } th[] = {
			{"spawn", BI_THREAD_SPAWN}, {"join", BI_THREAD_JOIN}, {"make", BI_CHAN_MAKE}, {"send", BI_CHAN_SEND}, {"recv", BI_CHAN_RECV},
			{"try_recv", BI_CHAN_TRY_RECV}, {"close", BI_CHAN_CLOSE}, {"len", BI_CHAN_LEN}, {"each", BI_CHAN_EACH},
		};
		for (u32 i = 0; i < sizeof th / sizeof *th; i++) if (!strcmp(nm, th[i].n)) return th[i].bi;
		return 0;
	}
	if (sk == SK_POOL) {
		static const struct { const char *n; int bi; } pool[] = {
			{"make", BI_POOL_MAKE}, {"insert", BI_POOL_INSERT}, {"remove", BI_POOL_REMOVE}, {"has", BI_POOL_HAS}, {"len", BI_POOL_LEN},
			{"cap", BI_POOL_CAP}, {"clear", BI_POOL_CLEAR}, {"slot", BI_POOL_SLOT}, {"eq", BI_POOL_EQ}, {"index", BI_POOL_INDEX},
			{"index_mut", BI_POOL_INDEX_MUT}, {"each", BI_POOL_EACH}, {"each_mut", BI_POOL_EACH_MUT}, {"free", BI_POOL_FREE},
		};
		for (u32 i = 0; i < sizeof pool / sizeof *pool; i++) if (!strcmp(nm, pool[i].n)) return pool[i].bi;
		return 0;
	}
	if (!strcmp(nm, "with_cap")) return BI_WITH_CAP;
	if (!strcmp(nm, "with_len")) return BI_WITH_LEN;
	if (!strcmp(nm, "ptr")) return BI_PTR;
	if (!strcmp(nm, "from_ptr")) return BI_FROM_PTR;
	if (!strcmp(nm, "as_bytes")) return (sk == SK_STR || sk == SK_STRING) ? BI_STR_AS_BYTES : BI_AS_BYTES;   /* Str.as_bytes is a view, Array.as_bytes a *u8 for C */
	if (!strcmp(nm, "as_bytes_mut")) return BI_AS_BYTES_MUT;
	if (!strcmp(nm, "size")) return BI_SIZE;
	for (int b = 1; b < BI_WITH_CAP; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) return b;
	return 0;
}

/* #builtin fn: no body, the compiler runs its own code for the call. Only std has them. */
static void bind_builtin_fn(u32 d, u32 n, int sk) {
	StrId name = decls.v[d].name;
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

/* fi is one file; its declarations go to its module, mods.v[fi].unit, with the module's other files */
static void collect_module(u32 fi) {
	u32 mi = mods.v[fi].unit;
	cur_mod = mi;
	u32 root = mods.v[fi].root;
	for (u32 i = 0; i < NB(root); i++) {
		u32 n = extra.v[NA(root) + i];
		StrId name = TOKSTR(NT(n));
		int kind = -1;
		switch (NK(n)) {
		case N_FN: kind = D_FN; break;
		case N_EXTERN: kind = D_EXTERN; break;
		case N_STRUCT: case N_UNION: case N_ERROR: case N_ERRSET: kind = D_TYPE; break;
		case N_STATIC: kind = D_STATIC; break;
		case N_IMPORT: kind = D_IMPORT; break;
		case N_USE: vpush(pending_uses, n); continue;
		}
		if (kind < 0) continue;
		if (kind == D_IMPORT) {
			/* the driver resolved the module index into node_aux */
			u32 target = node_aux[n];
			if (target == prelude_mod || target == prelude_array_mod || target == prelude_map_mod || target == prelude_string_mod || target == prelude_core_mod) {
				error_at(NT(n), "%s is the prelude, in every program: write %s::name with no import", str_of(NA(n)), str_of(mods.v[target].std_name));
				continue;
			}
			StrId alias = NB(n) != NONE ? NB(n) : mods.v[target].name;
			int prev = module_lookup(mi, alias);
			/* another file of the module imports it too: imports are the module's */
			if (prev >= 0 && decls.v[prev].kind == D_IMPORT && decls.v[prev].aux == target && toks.v[decls.v[prev].tok].mod != fi) continue;
			u32 d = new_decl(D_IMPORT, mi, alias, n, NT(n));
			decls.v[d].aux = target;
			if (prev >= 0) error_at(NT(n), "%s already declared%s%s", str_of(alias), other_file(prev, NT(n)), NB(n) == NONE ? ": import it under another name with as" : "");
			mtab_put(mi, alias, d);
			continue;
		}
		StrId key = kind == D_FN && is_op_name(name) ? op_decl_key(n, name) : name;
		int prev = module_lookup(mi, key);
		if (prev >= 0) {
			int both_fn = kind == D_FN && decls.v[prev].kind == D_FN;
			int plain_import = decls.v[prev].kind == D_IMPORT && NB(decls.v[prev].node) == NONE;
			error_at(NT(n), "%s already declared%s%s", str_of(name), other_file(prev, NT(n)), both_fn ? ": there is no overloading, give each its own name" :
				plain_import ? ": it names an import, give the import another name with as" : "");
			continue;
		}
		int sk = std_kind(mi);
		int is_bstruct = NK(n) == N_STRUCT && NX(n);
		int is_bfn = NK(n) == N_FN && NX(n);
		if ((is_bstruct || is_bfn) && sk == SK_NONE) { error_at(NT(n), "#builtin is only for std/"); continue; }
		/* a std struct named like a builtin type must be that builtin type's declaration */
		int own_name = is_bstruct && ((sk == SK_STR && name == S_Str) || (sk == SK_STRING && name == S_String) || (sk == SK_ARRAY && (name == S_Array || name == S_Slice)) || (sk == SK_MAP && name == S_Map));
		if (kind == D_TYPE && is_builtin_type_name(name) && !own_name) error_at(NT(n), "%s is a builtin type", str_of(name));
		u32 d = new_decl(kind, mi, name, n, NT(n));
		if (NF(n) & F_PUB) decls.v[d].flags |= DF_PUB;
		if (kind == D_STATIC && (NF(n) & F_MUT)) decls.v[d].flags |= DF_MUT;
		if (kind == D_STATIC && !(NF(n) & F_MUT)) decls.v[d].flags |= DF_RO;
		mtab_put(mi, key, d);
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
			int tk = NK(n) == N_STRUCT || NK(n) == N_ERROR ? TY_STRUCT : NK(n) == N_UNION ? TY_UNION : TY_ERRSET;
			TypeId t = type_new(tk, name);
			types.v[t].decl = d;
			if (NF(n) & F_OWN) types.v[t].flags |= TF_DECLOWN;
			if (NF(n) & F_PACKED) types.v[t].flags |= TF_PACKED;
			if (NK(n) == N_ERROR) { types.v[t].flags |= TF_ERROR; types.v[t].tag = next_error_tag++; }
			decls.v[d].type = t;
		}
	}
}

static void flatten_errset(TypeId set, TypeId member, u32 tok, VecU32 *out) {
	Type *m = &types.v[member];
	if (m->kind == TY_ERRSET) {
		if (m->flags & TF_BUSY) { error_at(tok, "error set %s contains itself", type_str(member)); return; }
		if (m->count == NONE) return;
		for (u32 i = 0; i < m->count; i++) flatten_errset(set, tfields.v[m->fields + i].type, tok, out);
		return;
	}
	if (!(m->flags & TF_ERROR)) { error_at(tok, "%s is not an error", type_str(member)); return; }
	for (u32 i = 0; i < out->n; i++) if (out->v[i] == member) return;
	vpush(*out, member);
}

static void resolve_errset(u32 d);

static void resolve_type_decl(u32 d) {
	cur_mod = decls.v[d].mod;
	fill_type(d, decls.v[d].type);
}

/* the fields or variants of declaration d, into type t (the declared type, or an instance) */
static void fill_type(u32 d, TypeId t) {
	u32 n = decls.v[d].node;
	u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	if (t == T_STR_ID || t == T_STRING_ID) {
		/* a #builtin struct has no fields in source: types_init seeded the private ones the runtime lays out */
		cur_mod = save_mod;
		return;
	}
	switch (NK(n)) {
	case N_STRUCT: fill_fields(t, NA(n), NB(n), 1); break;
	case N_ERROR: fill_fields(t, NA(n), NB(n), 0); break;
	case N_UNION: {
		types.v[t].fields = tfields.n; types.v[t].count = NB(n);
		for (u32 i = 0; i < NB(n); i++) {
			u32 v = extra.v[NA(n) + i];
			for (u32 j = 0; j < i; j++) if (tfields.v[types.v[t].fields + j].name == TOKSTR(NT(v))) error_at(NT(v), "variant %s declared twice", str_of(TOKSTR(NT(v))));
			TField tf = {TOKSTR(NT(v)), T_BAD_ID, 0, NT(v), 0}; vpush(tfields, tf);
		}
		for (u32 i = 0; i < NB(n); i++) {
			u32 v = extra.v[NA(n) + i];
			TypeId vt = type_new(TY_STRUCT, TOKSTR(NT(v)));
			types.v[vt].flags |= TF_VARIANT;
			types.v[vt].a = t; types.v[vt].b = i; types.v[vt].decl = d;
			if (NF(v) & F_HASFIELDS) fill_fields(vt, NB(v), NX(v), 0);
			else if (NA(v) != NONE) {
				types.v[vt].fields = tfields.n; types.v[vt].count = 1;
				TField tf = {S_value, T_BAD_ID, 0, NT(v), 0}; vpush(tfields, tf);
				TypeId pty = resolve_type(NA(v));   /* may grow tfields: store after */
				tfields.v[types.v[vt].fields].type = pty;
			}
			tfields.v[types.v[t].fields + i].type = vt;
		}
		break;
	}
	case N_ERRSET: resolve_errset(d); break;
	}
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
		if (types.v[m].kind == TY_ERRSET && types.v[m].decl != NONE && !types.v[m].count) resolve_errset(types.v[m].decl);
		flatten_errset(t, m, NT(tn), &members);
	}
	cur_mod = save;
	types.v[t].flags &= ~TF_BUSY;
	types.v[t].fields = tfields.n; types.v[t].count = members.n;
	for (u32 i = 0; i < members.n; i++) { TField tf = {types.v[members.v[i]].name, members.v[i], 0, NT(n), 0}; vpush(tfields, tf); }
	free(members.v);
}

static void sig_from(u32 d, u32 ps, u32 np, u32 ret, int is_extern) {
	Sig s = {0};
	s.pstart = sparams.n; s.np = np; s.node = decls.v[d].node; s.decl = d; s.is_extern = (u8)is_extern;
	s.is_unsafe = NK(decls.v[d].node) == N_FN && (NF(decls.v[d].node) & F_UNSAFEFN) != 0;
	s.local_first = s.local_end = NONE; s.link = NONE;
	for (u32 i = 0; i < np; i++) {
		u32 p = extra.v[ps + i];
		SigParam sp = {TOKSTR(NT(p)), T_BAD_ID, (NF(p) & F_OWN) ? 1 : 0, NB(p), NT(p), NONE};
		for (u32 j = 0; j < i; j++) if (sparams.v[s.pstart + j].name == sp.name) error_at(NT(p), "parameter %s declared twice", str_of(sp.name));
		vpush(sparams, sp);
	}
	for (u32 i = 0; i < np; i++) {
		TypeId pt = resolve_type(NA(extra.v[ps + i]));
		sparams.v[s.pstart + i].type = pt;
		if (types.v[pt].kind == TY_BLOCK) {
			s.is_inline = 1;
			if (is_extern) error_at(sparams.v[s.pstart + i].tok, "an extern cannot take a #block");
		}
		if (sparams.v[s.pstart + i].own && (types.v[pt].kind == TY_PTR || types.v[pt].kind == TY_BLOCK))
			error_at(sparams.v[s.pstart + i].tok, "%s cannot be own: a %s parameter only borrows", str_of(sparams.v[s.pstart + i].name), types.v[pt].kind == TY_PTR ? "pointer" : "#block");
		if (type_is_own(pt) && !sparams.v[s.pstart + i].own && types.v[pt].kind != TY_PTR)
			error_at(sparams.v[s.pstart + i].tok, "%s is own: write own %s: %s", type_str_bare(pt), str_of(sparams.v[s.pstart + i].name), type_str(pt));
	}
	s.ret = ret == NONE ? T_NOTHING_ID : resolve_type(ret);
	vpush(sigs, s);
	decls.v[d].aux = sigs.n - 1;
	if (s.is_inline) decls.v[d].flags |= DF_INLINE;
}

static int scan_block_calls(u32 n, StrId name, int depth);
static u32 sig_block_loops(u32 sig_id);

/* a generic function for these type arguments: its declaration parsed again into fresh
   nodes, its signature resolved with the parameters bound; the body is checked later */
static void push_span(u32 d, u32 lo, u32 hi);
/* lazy std: a function of a std module is checked only once something checked refers to it. fn_used[d] is that
   reference, set wherever the checker resolves a function: a call, a function value, an op_fmt a print reaches,
   an op_cmp a sort reaches. fn_checked[d] says its body was checked. Off for test builds and the library. */
static u8 *fn_used, *fn_checked; static u32 fn_used_n;
static inline void mark_fn_used(u32 d) { if (d < fn_used_n) fn_used[d] = 1; }
static u32 instantiate_fn(u32 d, const TypeId *args, u32 n, u32 tok) {
	Inst *have = inst_find(&fn_insts, d, args, n);
	if (have) return have->result;
	if (fn_insts.n > 20000) { error_at(tok, "too many instances of generic functions: one that calls itself with growing type arguments?"); return NONE; }
	u32 ft = NONE, prec = decl_tparams(d, &ft);
	u32 first = nodes.n;
	u32 node = reparse_decl(ft);
	sema_tables_grow();
	u32 d2 = new_decl(D_FN, decls.v[d].mod, decls.v[d].name, node, NT(node));
	decls.v[d2].flags = (u16)((decls.v[d].flags & DF_PUB) | DF_INSTANCE);
	node_ref[node] = d2;
	push_span(d2, first, node + 1);
	Inst in; memset(&in, 0, sizeof in);
	in.decl = d; in.n = n; in.result = d2; in.tok = tok;
	in.site = err_site != NONE && tok != NONE && mods.v[toks.v[tok].mod].is_std ? err_site : tok;
	for (u32 k = 0; k < n && k < 16; k++) in.args[k] = args[k];
	vpush(fn_insts, in);
	TEnv save = tenv; u32 save_mod = cur_mod; TypeId save_hint = generic_hint;
	cur_mod = decls.v[d].mod; generic_hint = NONE;
	tenv_set(prec, args);
	u32 rec = NA(node);
	u32 save_ctx = inst_ctx; int save_ctx_type = inst_ctx_type;
	inst_ctx = fn_insts.n - 1; inst_ctx_type = 0;   /* a bad type in the signature says which instance */
	sig_from(d2, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 0);
	inst_ctx = save_ctx; inst_ctx_type = save_ctx_type;
	tenv = save; cur_mod = save_mod; generic_hint = save_hint;
	Sig *s = &sigs.v[decls.v[d2].aux];
	if (s->is_inline) s->block_in_loop = BIL_PENDING;   /* found from the body at the first call */
	vpush(pending_insts, d2);
	return d2;
}

static const char *inst_name(u32 d, const TypeId *args, u32 n) {
	static __thread char b[512];
	int l = snprintf(b, sizeof b, "%s[", str_of(decls.v[d].name));
	for (u32 i = 0; i < n && l < 480; i++) l += snprintf(b + l, sizeof b - (size_t)l, "%s%s", i ? ", " : "", type_str(args[i]));
	snprintf(b + l, sizeof b - (size_t)l, "]");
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

/* ffi: what crosses to C. Numbers, bool and pointers, and by value a plain struct whose every
   field crosses on its own (a [N]T field too, when T does). The layout needs no conversion:
   declaration order and natural alignment are C's. On failure `path` names the way down to the
   offender ("Body.name", "Body.m[]"), `bad` is its type and `why` what is wrong with it. */
static int ffi_walk(TypeId t, char *path, size_t cap, TypeId *bad, const char **why) {
	Type *ty = &types.v[t];
	if (type_is_num(t) || ty->kind == TY_BOOL || ty->kind == TY_NOTHING) return 1;
	if (ty->kind == TY_PTR) {
		Type *p = &types.v[ty->a];
		if (type_is_num(ty->a) || p->kind == TY_BOOL || p->kind == TY_PTR || (p->kind == TY_STRUCT && !(p->flags & (TF_OWN))) || p->kind == TY_NOTHING) return 1;
		*bad = t; *why = "can't cross to C"; return 0;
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
	if (types.v[t].kind != TY_FIXED && ffi_walk(t, path, sizeof path, &bad, &why)) return 1;
	if (types.v[t].kind == TY_FIXED) { error_at(tok, "%s can't cross to C by value, put it in a struct", type_str(t)); return 0; }
	if (bad == t && types.v[t].kind == TY_STRUCT) error_at(tok, "%s %s", type_str(t), why);
	else if (bad == t) error_at(tok, "%s cannot cross an extern boundary%s", type_str(t), t == T_STR_ID ? ", pass ptr and len" : "");
	else error_at(tok, "%s: %s %s", path, type_str(bad), why);
	return 0;
}

/* does a type that crosses hold a pointer anywhere: C's pointers are 4 bytes on wasm32, pomarlang's 8 */
int ffi_holds_ptr(TypeId t) {
	Type *ty = &types.v[t];
	if (ty->kind == TY_PTR) return 1;
	if (ty->kind == TY_FIXED) return ffi_holds_ptr(ty->a);
	if (ty->kind != TY_STRUCT) return 0;
	for (u32 i = 0; i < ty->count; i++) if (ffi_holds_ptr(tfields.v[types.v[t].fields + i].type)) return 1;
	return 0;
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
			for (u32 i = 0; i < extra.v[rec + 1]; i++) if (NK(NA(extra.v[extra.v[rec] + i])) == N_TY_BLOCK) decls.v[d].flags |= DF_INLINE;
			continue;
		}
		if (dd->kind == D_FN) {
			u32 rec = NA(n);
			sig_from(d, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 0);
			if (decls.v[d].name == S_main && decls.v[d].mod == 0) main_decl = d;
		} else if (dd->kind == D_EXTERN) {
			u32 rec = NA(n);
			sig_from(d, extra.v[rec], extra.v[rec + 1], extra.v[rec + 2], 1);
			Sig *s = &sigs.v[decls.v[d].aux];
			s->link = extra.v[rec + 3];
			for (u32 i = 0; i < s->np; i++) ffi_check(sparams.v[s->pstart + i].type, sparams.v[s->pstart + i].tok);
			ffi_check(s->ret, NT(n));
		}
	}
}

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
static u32 arena_depth;

/* paths */
typedef struct { u32 parent, end; TypeId type; StrId name; u32 decl; } Path;
static VEC(Path) paths;
static VEC(u64) st;             /* consumed bits of the current point */

typedef struct { u64 *w; u32 n; } Snap;
/* two bits per path: bit 2p says consumed, bit 2p+1 says consumed as a whole (moved
   or released), not only through its own parts; plain fields stay readable in the
   second case only */
static Snap snap_take(void) {
	Snap s; s.n = paths.n; u32 nw = (2 * paths.n + 63) / 64;
	s.w = xrealloc(NULL, (nw ? nw : 1) * 8); memcpy(s.w, st.v, nw * 8); return s;
}
static void snap_restore(Snap s) {
	u32 nw = (2 * s.n + 63) / 64;
	memcpy(st.v, s.w, nw * 8);
	/* paths created after the snapshot keep their own bits; they are out of scope */
}
static void snap_free(Snap *s) { free(s->w); s->w = NULL; }
static int rawbit(u32 i) { return (st.v[i / 64] >> (i % 64)) & 1; }
static void setraw(u32 i, int v) { if (v) st.v[i / 64] |= 1ull << (i % 64); else st.v[i / 64] &= ~(1ull << (i % 64)); }
static int bit(u32 p) { return rawbit(2 * p); }
static int whole(u32 p) { return rawbit(2 * p + 1); }
static int snap_bit(Snap *s, u32 p) { return (s->w[(2 * p) / 64] >> ((2 * p) % 64)) & 1; }
static void setbit(u32 p, int v) { setraw(2 * p, v); if (!v) setraw(2 * p + 1, 0); }
static void setwhole(u32 p) { setraw(2 * p, 1); setraw(2 * p + 1, 1); }

static u32 add_path(u32 parent, TypeId type, StrId name, u32 decl) {
	Path p = {parent, 0, type, name, decl};
	vpush(paths, p);
	u32 id = paths.n - 1;
	while (st.n * 64 < 2 * paths.n) vpush(st, 0);
	setbit(id, 0);
	if (types.v[type].kind == TY_STRUCT && !type_cycle) {   /* a struct holding itself has no end */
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
			if (sp->type != t || !sp->own) continue;
			if (shown < 6) {
				const char *mn = dm == cur_mod ? NULL : hidden ? str_of(mods.v[dm].name) : mod_shown(dm);
				*l += (size_t)snprintf(buf + *l, cap - *l, "%s%s%s%s(own %s)", shown ? ", " : "", mn ? mn : "", mn ? "::" : "",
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
	u32 pre[] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod};
	for (u32 i = 0; i < 5; i++) if (pre[i] < mods.n && !sees[pre[i]]) sees[pre[i]] = 1;
	int shown = add_consumers(t, sees, 0, buf, &l, sizeof buf, &more);
	int k = types.v[t].kind;
	if (k == TY_ARRAY && shown < 6) l += (size_t)snprintf(buf + l, sizeof buf - l, "%sfor x in free(own ...)", shown++ ? ", " : "");
	if (k == TY_RESULT || k == TY_OPT) l += (size_t)snprintf(buf + l, sizeof buf - l, "%sif let x = own ... or orelse", shown++ ? ", " : "");
	if (k == TY_THREAD) l += (size_t)snprintf(buf + l, sizeof buf - l, "%sthread::join(own ...)", shown++ ? ", " : "");
	int hidden = 0;
	if (!shown) shown = hidden = add_consumers(t, sees, 1, buf, &l, sizeof buf, &more);
	free(sees);
	if (!shown) { note_at(tok, "nothing takes %s as own: end it with #unsafe forget(own x) where it is released", type_str_bare(t)); return; }
	if (more) l += (size_t)snprintf(buf + l, sizeof buf - l, ", and %d more", more);
	note_at(tok, "%s is consumed by: %s%s", type_str(t), buf, hidden ? ", in a module not imported here" : "");
}

/* own bindings of the scopes from `mark` up must be consumed */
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
			}
		}
	}
}

static void scope_push(void) { vpush(scope_marks, locals.n); }
static void scope_pop(u32 tok) {
	u32 mark = scope_marks.v[--scope_marks.n];
	check_consumed_from(mark, tok, "at end of scope");
	locals.n = mark;
}

static u32 declare_local(int kind, StrId name, TypeId type, u32 tok, int flags) {
	u32 d = new_decl(kind, cur_mod, name, NONE, tok);
	decls.v[d].type = type;
	decls.v[d].flags = (u16)flags;
	decls.v[d].aux2 = decls.v[d].vdepth = arena_depth;
	if (type_is_own(type) && !(flags & DF_BORROW)) decls.v[d].aux = add_path(NONE, type, name, d);
	Local l = {name, d};
	vpush(locals, l);
	return d;
}

static int lookup_local(StrId name) {
	for (u32 i = locals.n; i-- > 0;) if (locals.v[i].name == name) return (int)locals.v[i].decl;
	return -1;
}

/* A use in a block is a locals entry with this name, which no identifier has, and the D_IMPORT decl it
   names: it ends with its scope, and the own-value checks skip it. */
#define USE_NAME NONE

static void use_try(u32 target, StrId name, u32 tok, int *found) {
	int d = module_lookup(target, name);
	if (d < 0 || !(decls.v[d].flags & DF_PUB)) return;
	int k = decls.v[d].kind;
	if (k != D_FN && k != D_EXTERN && k != D_TYPE && k != D_STATIC) return;
	if (*found >= 0 && *found != d) {
		if (tok != NONE) {
			const char *a = mod_shown(decls.v[*found].mod), *b = mod_shown(target);
			error_at(tok, "%s is in both %s and %s, which are used here: write %s::%s or %s::%s", str_of(name), a, b, a, str_of(name), b, str_of(name));
		}
		return;
	}
	*found = d;
}

/* the decl a bare name finds through the uses module mod has in scope, or -1 */
static COLD int use_lookup(u32 mod, StrId name, u32 tok) {
	int found = -1;
	if (!block_uses && !mod_has_use[mod]) return -1;
	if (block_uses) for (u32 i = locals.n; i-- > use_floor;) {
		if (locals.v[i].name != USE_NAME) continue;
		Decl *u = &decls.v[locals.v[i].decl];
		if (u->mod == mod) use_try(u->aux, name, tok, &found);
	}
	if (mod_has_use[mod]) for (u32 i = 0; i < mod_uses.n; i++) if (mod_uses.v[i].owner == mod) use_try(mod_uses.v[i].target, name, tok, &found);
	return found;
}

/* "p: *mut Player", what a parameter needs to be written through: its type behind *mut, or the pointee's for a *T */
static COLD const char *param_mut_hint(u32 d) {
	static char buf[200];
	TypeId t = decls.v[d].type;
	if (t != NONE && types.v[t].kind == TY_PTR && !types.v[t].b) t = types.v[t].a;
	snprintf(buf, sizeof buf, "%s: *mut %s", str_of(decls.v[d].name), t == NONE || t == T_BAD_ID ? "T" : type_str(t));
	return buf;
}

static StrId node_text(u32 n, int whole);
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
	if (cand == NONE || is_op_name(cand)) return;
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
		if (kind == NEAR_TYPE ? k != D_TYPE : kind == NEAR_FN ? k != D_FN && k != D_EXTERN : kind == NEAR_MODULE ? k != D_IMPORT : kind == NEAR_CTOR ? k != D_FN : k != D_FN && k != D_EXTERN && k != D_STATIC) continue;
		if (module_lookup(mod, dd->name) != (int)d) continue;   /* only the module's own top-level names */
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
/* the closest field name of struct t */
static COLD const char *near_field(TypeId t, StrId name) {
	Near nr;
	if (types.v[t].kind != TY_STRUCT || !near_begin(&nr, name)) return "";
	for (u32 i = 0; i < types.v[t].count; i++) near_try(&nr, tfields.v[types.v[t].fields + i].name);
	return near_end(&nr);
}
/* the closest parameter name of signature sg */
static COLD const char *near_param(u32 sg, StrId name) {
	Near nr;
	if (!near_begin(&nr, name)) return "";
	for (u32 j = 0; j < sigs.v[sg].np; j++) near_try(&nr, sparams.v[sigs.v[sg].pstart + j].name);
	return near_end(&nr);
}
/* the closest function name a dot-call on a value of type rt could reach: this module's, the type's module's, the builtins' */
static COLD const char *near_dot(StrId name, TypeId rt) {
	Near nr;
	if (!near_begin(&nr, name)) return "";
	TypeId t = types.v[rt].kind == TY_PTR ? types.v[rt].a : rt;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	if (types.v[t].kind == TY_OPT || types.v[t].kind == TY_RESULT) t = types.v[t].a;   /* the names are the payload's */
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
		StrId pm[] = {S_str, S_array, S_map, S_string, S_core};
		for (u32 i = 0; i < sizeof pm / sizeof *pm; i++) near_try(&nr, pm[i]);
	}
	if (mod == cur_mod) {
		if (prelude_string_mod < mods.n && kind != NEAR_MODULE && kind != NEAR_CTOR) near_mod(&nr, prelude_string_mod, kind, 1);
		if (kind == NEAR_TYPE) {
			StrId bt[] = {S_Maybe, S_Str, S_String, S_Array, S_Slice, S_Map, S_Result, S_Nothing, S_Never, S_SourceLoc};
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
			if ((k == D_FN || k == D_EXTERN || k == D_TYPE || k == D_STATIC) && (decls.v[d].flags & DF_PUB) && !(decls.v[d].flags & DF_INSTANCE) && decls.v[d].mod < mods.n)
				vpush(mod_pub[decls.v[d].mod], d);
		}
	}
	for (u32 i = 0; i < mod_pub[target].n; i++) {
		u32 d = mod_pub[target].v[i];
		StrId name = decls.v[d].name;
		if (is_op_name(name)) continue;
		int c = module_lookup(owner, name);
		if (c < 0 || decls.v[c].kind == D_IMPORT) continue;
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
	int block_breakable;   /* break inside the block reaches a loop in the inline function */
	u32 arena;
	TypeId block_ret;
	u32 narrow_ev0;        /* narrow_ev when the loop began */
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

/* ======================================================================
 * Expressions
 * ====================================================================== */

enum { MV_BORROW, MV_MOVE, MV_RET };

static int suppress_use;
static int in_unsafe;
static int global_ok;   /* checking the place of #unsafe set or #unsafe &mut: a global let mut is writable */
static u32 for_block_body = NONE;   /* body supplied by a for loop to the call being checked */
static u32 for_node_cur = NONE;

/* dead: the token of a write that may have changed the place (NONE while it holds); read: its last use */
typedef struct { u32 place; TypeId vt; u32 off; int via_ptr; int ptr_mut; TypeId u; u32 dead, dead_ev, read, read_ev; } Narrow;
static VEC(Narrow) narrows;
static u32 narrow_ev;              /* counts reads and writes of narrowed places, to order them */
static u32 narrow_dead_node = NONE, narrow_dead_at;   /* the last place found with a dead narrowing, and its entry */
static u32 narrow_scrut = NONE;    /* a place matched again: no narrowing applies */
static u32 narrow_call_node = NONE;   /* the call whose arguments are being checked */

static TypeId check_expr(u32 n, TypeId exp);
static TypeId check_value(u32 n, TypeId exp, int mv);
static void check_stmt(u32 n);
static TypeId check_block(u32 n);
static TypeId check_block_value(u32 n, TypeId exp);
static TypeId check_if(u32 n, TypeId exp, int as_value);
static TypeId check_match(u32 n, TypeId exp, int as_value);
static void check_ifas(u32 n);
static TypeId check_ifas_v(u32 n, TypeId exp, int as_value);
static TypeId check_iflet_v(u32 n, TypeId exp, int as_value);
static TypeId check_call(u32 n, TypeId exp);
static void check_block_body(u32 *ptoks, u32 np, u32 body, TypeId bt, int kind_block, int own_block, int breakable, u32 tok, u32 rec_out);
/* what the next block's parameters may hold, from the values the call was given: DF_FRESH, DF_FOREIGN */
static int block_src_flags = DF_FOREIGN;
static int args_fresh_flags(const u32 *args, u32 n);

static TypeId set_type(u32 n, TypeId t) { node_type[n] = t; return t; }
/* a variant value used where no type is expected is a value of its enum */
static TypeId decay(TypeId t) { return (types.v[t].flags & TF_VARIANT) ? types.v[t].a : t; }

/* an untyped constant: number literals joined by arithmetic. It takes its type from
   the context, like a Go constant, and is folded to one value (fold_const) */
static int is_lit(u32 n) {
	switch (NK(n)) {
	case N_INT: case N_FLOAT: return 1;
	case N_UN: return (NX(n) == T_MINUS || NX(n) == T_TILDE) && is_lit(NA(n));
	case N_BIN:
		switch (NX(n)) {
		case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT:
		case T_AMP: case T_PIPE: case T_CARET: case T_SHL: case T_SHR: return is_lit(NA(n)) && is_lit(NB(n));
		}
	}
	return 0;
}
static int lit_has_float(u32 n) {
	switch (NK(n)) {
	case N_FLOAT: return 1;
	case N_UN: return lit_has_float(NA(n));
	case N_BIN: return lit_has_float(NA(n)) || lit_has_float(NB(n));
	}
	return 0;
}

static int is_place(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE || (node_cfl[n] & C_BUILTIN)) return 0;
		int k = decls.v[d].kind;
		return k == D_LOCAL || k == D_PARAM || k == D_STATIC;
	}
	case N_FIELDX: case N_INDEX: case N_DEREF: return 1;
	}
	return 0;
}

/* the binding a place starts from, not crossing pointers; NONE if it crosses one */
static u32 place_root(u32 n) {
	for (;;) {
		switch (NK(n)) {
		case N_IDENT: return node_ref[n];
		case N_FIELDX: case N_INDEX:
			if (node_cfl[n] & (C_AUTODEREF | C_NARROW_PTR)) return NONE;
			if (NK(n) == N_INDEX && types.v[node_type[NA(n)]].kind == TY_PTR) return NONE;
			n = NA(n); continue;
		default: return NONE;
		}
	}
}

static int writable(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE) return 0;
		if (node_cfl[n] & C_NARROW_PTR) return types.v[node_type[n]].b != 0;
		return (decls.v[d].flags & DF_MUT) != 0 && !(node_cfl[n] & C_RO);
	}
	case N_FIELDX:
		if (node_cfl[n] & C_NARROW_PTR) return types.v[node_type[n]].b != 0;
		if (node_cfl[n] & C_AUTODEREF) return types.v[node_type[NA(n)]].b != 0;
		return writable(NA(n));
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		if (types.v[bt].kind == TY_PTR) return types.v[bt].b != 0 && types.v[types.v[bt].a].kind != TY_STR;
		if (types.v[bt].kind == TY_STR) return 0;
		return writable(NA(n));
	}
	case N_DEREF: return types.v[node_type[NA(n)]].b != 0;
	}
	return 0;
}

/* the global let mut a place starts from, through fields, elements and pointers; NONE if none */
static u32 global_root(u32 n) {
	while (NK(n) == N_FIELDX || NK(n) == N_INDEX || NK(n) == N_DEREF) n = NA(n);
	if (NK(n) != N_IDENT && NK(n) != N_QUAL) return NONE;
	u32 d = node_ref[n];
	if (d == NONE || d >= decls.n || (node_cfl[n] & C_BUILTIN) || decls.v[d].kind != D_STATIC || !(decls.v[d].flags & DF_MUT)) return NONE;
	return d;
}

/* the ownership path a place names; exact = the place is the path itself */
static u32 place_path(u32 n, int *exact) {
	*exact = 0;
	switch (NK(n)) {
	case N_IDENT: {
		u32 d = node_ref[n];
		if (d == NONE || (node_cfl[n] & (C_BUILTIN | C_NARROW))) return NONE;
		if (decls.v[d].kind != D_LOCAL && decls.v[d].kind != D_PARAM) return NONE;
		if (decls.v[d].aux == NONE) return NONE;
		*exact = 1;
		return decls.v[d].aux;
	}
	case N_FIELDX: {
		if (node_cfl[n] & (C_AUTODEREF | C_NARROW)) return NONE;
		int ex;
		u32 b = place_path(NA(n), &ex);
		if (b == NONE) return NONE;
		if (!ex) return b;
		StrId f = TOKSTR(NT(n));
		for (u32 c = b + 1; c < paths.v[b].end; c = paths.v[c].end) if (paths.v[c].name == f) { *exact = 1; return c; }
		return b;
	}
	}
	return NONE;
}

/* the arena depth of the binding a place is rooted in; as_value: of the value the
   binding holds, which a let of an outer value keeps below the binding's own depth */
static int place_root_depth_of(u32 n, int as_value) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: { u32 d = node_ref[n]; if (d == NONE) return 0; return decls.v[d].kind == D_LOCAL ? (int)(as_value ? decls.v[d].vdepth : decls.v[d].aux2) : 0; }
	case N_FIELDX: case N_INDEX: return (node_cfl[n] & C_AUTODEREF) ? 0 : place_root_depth_of(NA(n), as_value);
	case N_MARK: return place_root_depth_of(NA(n), as_value);
	case N_DEREF:
		if (node_cfl[n] & C_USERIDX) {   /* x[i] through index: as deep as x */
			u32 r = NA(NA(n));
			while (NK(r) == N_ADDR || NK(r) == N_MARK) r = NA(r);
			return place_root_depth_of(r, as_value);
		}
		return 0;
	}
	return 0;
}
static int place_root_depth(u32 n) { return place_root_depth_of(n, 0); }
/* the arena depth a value's memory may belong to */
static int in_depth(u32 d);
static int value_depth(u32 n) {
	switch (NK(n)) {
	case N_IN: return in_depth(NA(n));   /* memory where dest's is */
	case N_IDENT: case N_QUAL: case N_FIELDX: case N_INDEX: return place_root_depth_of(n, 1);
	case N_MARK: return value_depth(NA(n));
	case N_STR: case N_EMBED: case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: return 0;
	case N_TYPEREF: return 0;
	case N_CALL: case N_DOTCALL:
		/* a struct, enum or variant constructor allocates nothing: it is as inner as
		   its innermost memory-holding field (fields of plain data do not count) */
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && node_type[n] != T_BAD_ID && types.v[node_type[n]].kind == TY_STRUCT) {
			TypeId t = node_type[n];
			int d = 0;
			if (node_aux[n] == NONE) return 0;   /* the arguments did not check */
			for (u32 i = 0; i < types.v[t].count; i++) {
				if (!(types.v[tfields.v[types.v[t].fields + i].type].flags & TF_HOLDS_MEM)) continue;
				if (extra.v[node_aux[n] + i] == NONE) continue;   /* a field left out, after its error */
				int fd = value_depth(extra.v[node_aux[n] + i]);
				if (fd > d) d = fd;
			}
			return d;
		}
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n], rec = node_aux[n];
			/* some/ok/err only wrap their argument */
			if ((b == BI_SOME || b == BI_OK || b == BI_ERR) && rec != NONE && extra.v[rec] == 1) return value_depth(extra.v[rec + 1]);
			if (b == BI_MEM_AT && rec != NONE) return value_depth(extra.v[rec + 1]);   /* points where p points */
		}
		break;
	}
	return (int)arena_depth;
}
/* the lexical depth of the memory in(dest) allocates in: a place's binding for &x, else the value's */
static int in_depth(u32 d) {
	while (NK(d) == N_MARK) d = NA(d);
	if (NK(d) == N_ADDR) return place_root_depth(NA(d));
	return value_depth(d);
}
static void check_escape(u32 val, TypeId t, int target_depth, u32 tok) {
	if (!(types.v[t].flags & TF_HOLDS_MEM)) return;
	int vd = value_depth(val);
	if (vd > target_depth) error_at(tok, "this value holds memory of an inner arena block and cannot leave it: make it the value of an arena expression, x = arena { ... }, or allocate it with in(...)");
}

/* ---- stack addresses: &x of a local lives only as long as the function ----
   A pointer to a local may sit in other locals and be passed to calls, but it
   cannot be returned or stored anywhere that outlives the function. */
static int is_local_decl(u32 d) {
	if (d == NONE) return 0;
	int k = decls.v[d].kind;
	return k == D_LOCAL || k == D_PARAM;
}
/* is this place memory of the current function's stack frame? */
static int place_on_stack(u32 n) {
	switch (NK(n)) {
	case N_IDENT: return is_local_decl(node_ref[n]);
	case N_MARK: return place_on_stack(NA(n));
	case N_FIELDX: return (node_cfl[n] & C_AUTODEREF) ? 0 : place_on_stack(NA(n));
	case N_INDEX: {   /* a [N]T is inline; Array, Map and String elements live in an arena */
		TypeId bt = node_type[NA(n)];
		return bt != NONE && types.v[bt].kind == TY_FIXED && place_on_stack(NA(n));
	}
	}
	return 0;
}
/* the local a place starts from, or NONE */
static u32 place_local_root(u32 n) {
	for (;;) {
		switch (NK(n)) {
		case N_IDENT: return is_local_decl(node_ref[n]) ? node_ref[n] : NONE;
		case N_MARK: case N_FIELDX: case N_INDEX: n = NA(n); continue;
		}
		return NONE;
	}
}
/* does a value of this type hold a raw pointer? Str, Array, String and Map point
   into arenas only, so a call can hand back a stack address only through a *T */
static int type_has_ptr(TypeId t) {
	if (type_cycle) return 0;   /* a type that contains itself has no end to walk; the program has its error */
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_PTR: case TY_THREAD: return 1;   /* a thread holds its argument */
	case TY_OPT: case TY_FIXED: return type_has_ptr(ty->a);
	case TY_STRUCT: case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_has_ptr(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* may this value hold the address of stack memory? */
static int stack_addr(u32 n) {
	if (n == NONE) return 0;
	switch (NK(n)) {
	case N_ADDR: return place_on_stack(NA(n)) || stack_addr(NA(n));
	case N_MARK: case N_UNSAFE: return stack_addr(NA(n));
	case N_IN: return stack_addr(NB(n));
	case N_IDENT: case N_FIELDX: case N_INDEX: {
		u32 r = place_local_root(n);
		return r != NONE && (decls.v[r].flags & DF_STACKPTR);
	}
	case N_IF: return NB(n) != NONE && (stack_addr(extra.v[NB(n)]) || stack_addr(extra.v[NB(n) + 1]));
	case N_IFAS: return stack_addr(extra.v[NB(n) + 1]) || (extra.v[NB(n) + 2] != NONE && stack_addr(extra.v[NB(n) + 2]));
	case N_IFLET: return stack_addr(extra.v[NA(n) + 1]) || (extra.v[NA(n) + 2] != NONE && stack_addr(extra.v[NA(n) + 2]));
	case N_CALL: case N_DOTCALL: {
		TypeId t = node_type[n];
		if (t == NONE || !type_has_ptr(t)) return 0;
		/* a constructor, some/ok/err, or any call that could hand a pointer argument back */
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && types.v[t].kind == TY_STRUCT) {
			for (u32 i = 0; i < types.v[t].count; i++) if (stack_addr(extra.v[node_aux[n] + i])) return 1;
			return 0;
		}
		if (NK(n) == N_DOTCALL && stack_addr(NA(n))) return 1;   /* the receiver is an argument too */
		u32 rec = NB(n);
		if (rec == NONE) return 0;
		for (u32 i = 0; i < extra.v[rec]; i++) {
			u32 a = extra.v[rec + 1 + i];
			if (NK(a) == N_NAMED) a = NA(a);
			if (stack_addr(a)) return 1;
		}
		return 0;
	}
	}
	return 0;
}
/* ---- views of stack bytes: x.slice(i, j) of a local [N]T ----
   A second taint besides the pointer one. The view is an Array(T) whose buffer is the local array itself, so it
   is dangerous in any type that holds memory: an Array, a Str made from it with Str.from_bytes, a struct of
   those. It travels through lets, sets, struct literals and any call that receives it and returns memory.
   A pointer to a local Array or Str header is not a view: what such a header points to is arena memory. */

/* is this place's memory in the current function's stack frame? Unlike place_on_stack it looks through a
   pointer that is itself known to point into the frame, and a temporary lives there too. */
static int place_stack_mem(u32 n) {
	switch (NK(n)) {
	case N_IDENT: return is_local_decl(node_ref[n]);
	case N_MARK: return place_stack_mem(NA(n));
	case N_FIELDX: return (node_cfl[n] & C_AUTODEREF) ? stack_addr(NA(n)) : place_stack_mem(NA(n));
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		if (bt == NONE) return 0;
		if (types.v[bt].kind == TY_PTR) return stack_addr(NA(n));
		return types.v[bt].kind == TY_FIXED && place_stack_mem(NA(n));
	}
	case N_DEREF: return stack_addr(NA(n));
	case N_STR: case N_EMBED: return 0;
	}
	return !is_place(n);   /* a temporary */
}
/* is this place a fixed array, or an element of one? */
static int is_fixed_bytes(u32 n) {
	while (NK(n) == N_MARK) n = NA(n);
	if (NK(n) == N_INDEX) { TypeId bt = node_type[NA(n)]; return bt != NONE && types.v[bt].kind == TY_FIXED; }
	TypeId t = node_type[n];
	return t != NONE && types.v[t].kind == TY_FIXED;
}
/* an argument that makes a *Slice over a [N]T living in this frame: what a call gets is a view of stack bytes */
static int stack_view(u32 n);
static int slice_of_stack(u32 a) {
	while (NK(a) == N_NAMED) a = NA(a);
	TypeId c = node_conv[a];
	if (c == NONE || types.v[c].kind != TY_PTR || types.v[types.v[c].a].kind != TY_SLICE) return 0;
	TypeId t = node_type[a];
	if (t == NONE) return 0;
	if (types.v[t].kind == TY_FIXED) return place_stack_mem(NK(a) == N_MARK ? NA(a) : a);
	if (types.v[t].kind == TY_PTR && types.v[types.v[t].a].kind == TY_FIXED) return stack_addr(a) || stack_view(a);
	return 0;
}
static int stack_view(u32 n) {
	if (n == NONE) return 0;
	switch (NK(n)) {
	case N_ADDR: {
		u32 pl = NA(n);
		if (is_fixed_bytes(pl) && place_stack_mem(pl)) return 1;   /* &buf, &buf[i] of a local array */
		u32 r = place_local_root(pl);
		return r != NONE && (decls.v[r].flags & DF_STACKVIEW);     /* a pointer to a local that holds a view */
	}
	case N_MARK: case N_UNSAFE: case N_NAMED: return stack_view(NA(n));
	case N_IN: return stack_view(NB(n));
	case N_IDENT: case N_FIELDX: case N_INDEX: {
		u32 r = place_local_root(n);
		return r != NONE && (decls.v[r].flags & DF_STACKVIEW);
	}
	case N_IF: return NB(n) != NONE && (stack_view(extra.v[NB(n)]) || stack_view(extra.v[NB(n) + 1]));
	case N_IFAS: return stack_view(extra.v[NB(n) + 1]) || (extra.v[NB(n) + 2] != NONE && stack_view(extra.v[NB(n) + 2]));
	case N_IFLET: return stack_view(extra.v[NA(n) + 1]) || (extra.v[NA(n) + 2] != NONE && stack_view(extra.v[NA(n) + 2]));
	case N_ARRAYLIT: case N_FIXEDLIT: {
		if (NK(n) == N_ARRAYLIT) { for (u32 i = 0; i < NB(n); i++) if (stack_view(extra.v[NA(n) + i])) return 1; return 0; }
		u32 rec = NB(n), cnt = extra.v[rec + 1];
		for (u32 i = 0; i < cnt; i++) if (stack_view(extra.v[rec + 2 + i])) return 1;
		return 0;
	}
	case N_ANONLIT: { for (u32 i = 0; i < NB(n); i++) if (stack_view(extra.v[NA(n) + i])) return 1; return 0; }
	case N_CALL: case N_DOTCALL: {
		TypeId t = node_type[n];
		if (t == NONE || !(types.v[t].flags & TF_HOLDS_MEM)) return 0;
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n];
			if (b == BI_CLONE || b == BI_FMT) return 0;   /* fresh memory */
			if (b == BI_SLICE) {
				/* the source of a view: a slice of a fixed array that lives in this frame */
				u32 rec = node_aux[n];
				u32 recv = rec != NONE && extra.v[rec] ? extra.v[rec + 1] : NONE;
				if (recv != NONE) {
					TypeId rt = node_type[recv];
					if (rt != NONE && types.v[rt].kind == TY_FIXED) return place_stack_mem(recv);
					if (rt != NONE && types.v[rt].kind == TY_PTR && types.v[types.v[rt].a].kind == TY_FIXED) return stack_addr(recv) || stack_view(recv);
				}
			}
		}
		if (NK(n) == N_DOTCALL && (stack_view(NA(n)) || slice_of_stack(NA(n)))) return 1;
		u32 rec = NB(n);
		if (rec == NONE) return 0;
		for (u32 i = 0; i < extra.v[rec]; i++) { u32 a = extra.v[rec + 1 + i]; if (stack_view(a) || slice_of_stack(a)) return 1; }
		return 0;
	}
	}
	return 0;
}

/* place: where the value goes, or NONE for a return or a container element */
static void check_stack_escape(u32 val, TypeId t, u32 place, u32 tok) {
	if (t == NONE) return;
	int ptr = type_has_ptr(t) && stack_addr(val);
	int view = (types.v[t].flags & TF_HOLDS_MEM) && stack_view(val);
	if (!ptr && !view) return;
	if (place != NONE && place_on_stack(place)) {
		u32 r = place_local_root(place);
		if (r != NONE) decls.v[r].flags |= (ptr ? DF_STACKPTR : 0) | (view ? DF_STACKVIEW : 0);
		return;
	}
	if (view) error_at(tok, place == NONE ? "this is a view of a local array, which ends with the function"
		: "a view of a local array cannot be stored here: it would outlive the function");
	else error_at(tok, place == NONE ? "this points into a local variable, which ends with the function"
		: "a pointer into a local variable cannot be stored here: it would outlive the function");
}

/* a.slice(i, j) without &mut or mut, and s.as_bytes(): a view that must not become writable */
static int ro_view(u32 n) {
	return (NK(n) == N_CALL || NK(n) == N_DOTCALL) && (node_cfl[n] & (C_BUILTIN | C_RO)) == (C_BUILTIN | C_RO) && (node_ref[n] == BI_SLICE || node_ref[n] == BI_STR_AS_BYTES);
}
static void check_launder(u32 n, TypeId t, u32 tok) {
	if ((types.v[t].flags & TF_HAS_MUT) && (((node_cfl[n] & C_RO) && is_place(n)) || ro_view(n)))
		error_at(tok, "read-only value cannot be stored as %s: it holds a *mut", type_str(t));
}

/* ---- fresh memory: what this function allocated in the current arena ----
   A third taint, next to the two stack ones. An arena block this function was called in ends before a
   place behind a pointer, a global, or a buffer the function was handed. A store of fresh memory there
   must say where the memory goes: in(dest) e allocates e where dest's memory is. */

/* the local whose own memory n reads, or NONE when n reads through a pointer */
static u32 fresh_root(u32 n) {
	for (;;) {
		switch (NK(n)) {
		case N_IDENT: return (node_cfl[n] & C_NARROW_PTR) ? NONE : node_ref[n];
		case N_MARK: n = NA(n); continue;
		case N_FIELDX: if (node_cfl[n] & C_AUTODEREF) return NONE; n = NA(n); continue;
		case N_INDEX: {
			TypeId bt = node_type[NA(n)];
			if ((node_cfl[n] & C_AUTODEREF) || bt == NONE || types.v[bt].kind == TY_PTR) return NONE;
			n = NA(n); continue;
		}
		}
		return NONE;
	}
}
static int fresh_value(u32 n);
/* inside in(...): what is allocated there goes to dest, but a fresh value read from a local stays fresh */
static int fresh_in;
static int fresh_branch(u32 b) {
	if (b == NONE) return 0;
	if (NK(b) != N_BLOCK) return fresh_value(b);
	if (!NB(b)) return 0;
	u32 last = extra.v[NA(b) + NB(b) - 1];
	return NK(last) == N_EXPRSTMT && fresh_value(NA(last));
}
/* may this value hold memory this function allocated in the current arena? */
static int fresh_value(u32 n) {
	if (n == NONE) return 0;
	TypeId t = node_type[n];
	if (t == NONE || t >= types.n || !(types.v[t].flags & TF_HOLDS_MEM)) return 0;
	switch (NK(n)) {
	case N_MARK: case N_UNSAFE: case N_NAMED: case N_ADDR: return fresh_value(NA(n));
	case N_CAST: return fresh_value(NB(n));
	case N_IN: { int save = fresh_in; fresh_in = 1; int r = fresh_value(NB(n)); fresh_in = save; return r; }
	case N_ARRAYLIT:   /* an Array is a new buffer; a [N]T literal is inline and holds what its elements hold */
		if (types.v[t].kind == TY_FIXED || fresh_in) { for (u32 i = 0; i < NB(n); i++) if (fresh_value(extra.v[NA(n) + i])) return 1; return 0; }
		return 1;
	case N_ARENA: case N_BIN: return !fresh_in;
	case N_IDENT: case N_FIELDX: case N_INDEX: {
		u32 r = fresh_root(n);
		return r != NONE && decls.v[r].kind == D_LOCAL && (decls.v[r].flags & DF_FRESH);
	}
	case N_IF: return NB(n) != NONE && (fresh_branch(extra.v[NB(n)]) || fresh_branch(extra.v[NB(n) + 1]));
	case N_IFAS: return fresh_branch(extra.v[NB(n) + 1]) || fresh_branch(extra.v[NB(n) + 2]);
	case N_IFLET: return fresh_branch(extra.v[NA(n) + 1]) || fresh_branch(extra.v[NA(n) + 2]);
	case N_ORELSE: return fresh_value(NA(n)) || fresh_branch(extra.v[NB(n) + 2]);
	case N_MATCH: {
		u32 rec = NB(n), na = extra.v[rec + 1];
		for (u32 i = 0; i < na; i++) if (fresh_branch(NA(extra.v[rec + 2 + i]))) return 1;
		return 0;
	}
	case N_ANONLIT: { for (u32 i = 0; i < NB(n); i++) if (fresh_value(extra.v[NA(n) + i])) return 1; return 0; }
	case N_FIXEDLIT: {
		u32 rec = NB(n), cnt = extra.v[rec + 1];
		for (u32 i = 0; i < cnt; i++) if (fresh_value(extra.v[rec + 2 + i])) return 1;
		return 0;
	}
	case N_CALL: case N_DOTCALL: {
		/* a constructor allocates nothing: it holds what its fields hold */
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && types.v[t].kind == TY_STRUCT) {
			if (node_aux[n] == NONE) return 0;
			for (u32 i = 0; i < types.v[t].count; i++) {
				u32 a = extra.v[node_aux[n] + i];
				if (a != NONE && (types.v[tfields.v[types.v[t].fields + i].type].flags & TF_HOLDS_MEM) && fresh_value(a)) return 1;
			}
			return 0;
		}
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n], rec = node_aux[n];
			switch (b) {
			case BI_CLONE: case BI_FMT: case BI_WITH_CAP: case BI_WITH_LEN: case BI_POOL_MAKE: case BI_CHAN_MAKE: case BI_THREAD_JOIN:
			case BI_CHAN_RECV: case BI_CHAN_TRY_RECV: case BI_MEM_ALLOC: case BI_MEM_ALLOC_ZEROED: return !fresh_in;
			}
			/* the rest wrap, or hand back a view of, what they are given */
			if (NK(n) == N_DOTCALL && fresh_value(NA(n))) return 1;
			if (rec != NONE) for (u32 i = 0; i < extra.v[rec]; i++) if (fresh_value(extra.v[rec + 1 + i])) return 1;
			return 0;
		}
		/* a function that returns memory may have allocated it; a raw *T points at memory that was there */
		return !fresh_in && types.v[t].kind != TY_PTR;
	}
	}
	return 0;
}
/* does a value of t hold a buffer that can be written into: an Array, Slice, Map, String or Pool, by value */
static int type_has_buf(TypeId t) {
	if (type_cycle || t == NONE) return 0;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_ARRAY: case TY_SLICE: case TY_MAP: case TY_STRING: case TY_POOL: return 1;
	case TY_OPT: case TY_FIXED: return type_has_buf(ty->a);
	case TY_RESULT: return type_has_buf(ty->a) || type_has_buf(ty->b);
	case TY_STRUCT: case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_has_buf(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
static int foreign_value(u32 n);
/* a part of a value: only a buffer someone could push into makes the whole foreign */
static int foreign_part(u32 n) { return n != NONE && type_has_buf(node_type[n]) && foreign_value(n); }
static int foreign_branch(u32 b) {
	if (b == NONE) return 0;
	if (NK(b) != N_BLOCK) return foreign_value(b);
	if (!NB(b)) return 0;
	u32 last = extra.v[NA(b) + NB(b) - 1];
	return NK(last) == N_EXPRSTMT && foreign_value(NA(last));
}
/* may this value hold memory from elsewhere: a parameter's, a global's, one behind a pointer? A value
   can be both this and fresh: names orelse Array(Str).with_cap(4) */
static int foreign_value(u32 n) {
	if (n == NONE) return 0;
	TypeId t = node_type[n];
	if (t == NONE || t >= types.n || !(types.v[t].flags & TF_HOLDS_MEM)) return 0;
	if (!fresh_value(n)) return 1;
	switch (NK(n)) {
	case N_MARK: case N_UNSAFE: case N_NAMED: case N_ADDR: return foreign_value(NA(n));
	case N_CAST: return foreign_value(NB(n));
	case N_IN: return 1;
	case N_ARRAYLIT:
		if (types.v[t].kind == TY_FIXED) { for (u32 i = 0; i < NB(n); i++) if (foreign_part(extra.v[NA(n) + i])) return 1; }
		return 0;
	case N_IDENT: case N_FIELDX: case N_INDEX: {
		u32 r = fresh_root(n);
		return r == NONE || decls.v[r].kind != D_LOCAL || (decls.v[r].flags & DF_FOREIGN);
	}
	case N_IF: return NB(n) != NONE && (foreign_branch(extra.v[NB(n)]) || foreign_branch(extra.v[NB(n) + 1]));
	case N_IFAS: return foreign_branch(extra.v[NB(n) + 1]) || foreign_branch(extra.v[NB(n) + 2]);
	case N_IFLET: return foreign_branch(extra.v[NA(n) + 1]) || foreign_branch(extra.v[NA(n) + 2]);
	case N_ORELSE: return foreign_value(NA(n)) || foreign_branch(extra.v[NB(n) + 2]);
	case N_MATCH: {
		u32 rec = NB(n), na = extra.v[rec + 1];
		for (u32 i = 0; i < na; i++) if (foreign_branch(NA(extra.v[rec + 2 + i]))) return 1;
		return 0;
	}
	case N_ANONLIT: { for (u32 i = 0; i < NB(n); i++) if (foreign_part(extra.v[NA(n) + i])) return 1; return 0; }
	case N_FIXEDLIT: {
		u32 rec = NB(n), cnt = extra.v[rec + 1];
		for (u32 i = 0; i < cnt; i++) if (foreign_part(extra.v[rec + 2 + i])) return 1;
		return 0;
	}
	case N_CALL: case N_DOTCALL: {
		if (NK(n) == N_CALL && NK(NA(n)) == N_TYPEREF && node_ref[n] == NONE && types.v[t].kind == TY_STRUCT) {
			for (u32 i = 0; i < types.v[t].count; i++) {
				u32 a = extra.v[node_aux[n] + i];
				if (a != NONE && (types.v[tfields.v[types.v[t].fields + i].type].flags & TF_HOLDS_MEM) && foreign_part(a)) return 1;
			}
			return 0;
		}
		if (node_cfl[n] & C_BUILTIN) {
			u32 b = node_ref[n], rec = node_aux[n];
			switch (b) {
			case BI_CLONE: case BI_FMT: case BI_WITH_CAP: case BI_WITH_LEN: case BI_POOL_MAKE: case BI_CHAN_MAKE: case BI_THREAD_JOIN:
			case BI_CHAN_RECV: case BI_CHAN_TRY_RECV: case BI_MEM_ALLOC: case BI_MEM_ALLOC_ZEROED: return 0;
			}
			if (NK(n) == N_DOTCALL && foreign_part(NA(n))) return 1;
			if (rec != NONE) for (u32 i = 0; i < extra.v[rec]; i++) if (foreign_part(extra.v[rec + 1 + i])) return 1;
			return 0;
		}
		return 0;
	}
	}
	return 0;
}
/* the flags a local bound to val takes: fresh, foreign, or both */
static int fresh_flags(u32 val) {
	return (fresh_value(val) ? DF_FRESH : 0) | (foreign_value(val) ? DF_FOREIGN : 0);
}
/* a pattern binding d takes its freshness from val, what it binds from */
static void bind_fresh(u32 d, u32 val) {
	if (d != NONE && (types.v[decls.v[d].type].flags & TF_HOLDS_MEM)) decls.v[d].flags |= fresh_flags(val);
}
/* a block's parameters hold what its call was given, or what the callee made of it */
static int args_fresh_flags(const u32 *args, u32 n) {
	int f = 0, g = 0;
	for (u32 i = 0; i < n; i++) {
		u32 a = args[i];
		if (a == NONE) continue;
		while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);   /* &mut a: what a holds */
		f |= fresh_value(a); g |= foreign_value(a);
	}
	return (f ? DF_FRESH : 0) | (g || !f ? DF_FOREIGN : 0);
}
/* is the buffer of this container (an Array, Map, String, Pool, or a pointer to one) one this function was handed? */
static int place_outside(u32 n);
static int buffer_outside(u32 c) {
	while (NK(c) == N_MARK || NK(c) == N_ADDR) c = NA(c);
	TypeId t = node_type[c];
	if (t == NONE || types.v[t].kind == TY_PTR) return 1;
	if (place_outside(c)) return 1;
	u32 r = fresh_root(c);
	return r == NONE || decls.v[r].kind != D_LOCAL || (decls.v[r].flags & DF_FOREIGN);
}
/* does a store into this place put memory where this function cannot see the arena? */
static int place_outside(u32 n) {
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: {
		u32 d = node_ref[n];
		if (d == NONE) return 0;
		return (node_cfl[n] & C_NARROW_PTR) || decls.v[d].kind == D_STATIC;
	}
	case N_MARK: return place_outside(NA(n));
	case N_FIELDX: return (node_cfl[n] & C_AUTODEREF) || place_outside(NA(n));
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		if ((node_cfl[n] & C_AUTODEREF) || bt == NONE || types.v[bt].kind == TY_PTR) return 1;
		if (types.v[bt].kind == TY_FIXED) return place_outside(NA(n));
		return buffer_outside(NA(n));   /* an element of a buffer */
	}
	case N_DEREF: return 1;
	}
	return 0;
}
/* the pointer, buffer or global a store into this place lands in: what in(...) should name */
/* n is a global's name, plain or module-qualified */
static int names_global(u32 n) {
	return (NK(n) == N_IDENT || NK(n) == N_QUAL) && node_ref[n] != NONE && !(node_cfl[n] & C_BUILTIN) && decls.v[node_ref[n]].kind == D_STATIC;
}
static u32 store_dest(u32 n) {
	switch (NK(n)) {
	case N_MARK: return store_dest(NA(n));
	case N_FIELDX: return (node_cfl[n] & C_AUTODEREF) ? NA(n) : store_dest(NA(n));
	case N_INDEX: {
		TypeId bt = node_type[NA(n)];
		if (!(node_cfl[n] & C_AUTODEREF) && bt != NONE && types.v[bt].kind == TY_FIXED) return store_dest(NA(n));
		return NA(n);
	}
	case N_DEREF: return (node_cfl[n] & C_USERIDX) ? n : NA(n);
	}
	return n;
}
/* the hint names dest, the pointer, global or buffer the store lands in: not a buffer behind a pointer, which may be a literal */
static void check_fresh_store(u32 val, TypeId t, u32 dest, u32 tok) {
	if (t == NONE || !(types.v[t].flags & TF_HOLDS_MEM) || !fresh_value(val)) return;
	while (NK(dest) == N_MARK || NK(dest) == N_ADDR) dest = NA(dest);
	int global = names_global(dest);
	if (node_text(dest, 0) == NONE || node_text(val, 0) == NONE) {   /* no source text to show the fix on */
		error_at(tok, global ? "fresh memory stored into a global, which outlives every arena block: allocate it with in(the global)"
			: "fresh memory stored through a pointer or a buffer whose arena this function cannot see: allocate it with in(that pointer or buffer)");
		return;
	}
	const char *d = arg_text(dest), *v = arg_text(NK(val) == N_IN ? NB(val) : val);
	/* memory already made, read from a local: in(...) alone allocates nothing, the value must be copied there */
	fresh_in = 1; int made = fresh_value(val); fresh_in = 0;
	const char *cl = made ? "clone(" : "", *cr = made ? ")" : "";
	if (global) error_at(tok, "fresh memory stored into the global %s, which outlives every arena block: write in(%s) %s%s%s", d, d, cl, v, cr);
	else error_at(tok, "fresh memory stored through %s, whose arena this function cannot see: write in(%s) %s%s%s", d, d, cl, v, cr);
}
/* a store into a container's buffer: push, insert_at, put, pool::insert */
static void check_fresh_push(u32 cont, u32 val, TypeId t) {
	if (buffer_outside(cont)) check_fresh_store(val, t, cont, NT(val));
}
/* a local takes on what is stored in it */
static void taint_local(u32 place, u32 val, TypeId t) {
	if (t == NONE || !(types.v[t].flags & TF_HOLDS_MEM)) return;
	u32 r = fresh_root(place);
	if (r == NONE || decls.v[r].kind != D_LOCAL) return;
	decls.v[r].flags |= fresh_flags(val);
}

static int widen_ok(TypeId from, TypeId to) {
	if (type_is_int(from) && type_is_int(to)) {
		int sf = type_is_signed(from), st2 = type_is_signed(to);
		if (sf == st2) return type_bits(to) >= type_bits(from);
		if (!sf && st2) return type_bits(to) > type_bits(from);
		return 0;
	}
	if (type_is_int(from) && type_is_float(to)) return types.v[to].kind == TY_F64 || type_bits(from) <= 16;
	if (types.v[from].kind == TY_F32 && types.v[to].kind == TY_F64) return 1;
	return 0;
}

static int is_error_kind(TypeId t) { return (types.v[t].flags & TF_ERROR) || types.v[t].kind == TY_ERRSET; }

/* A value converts to a Result by itself: an error (or set) that widens to E becomes err, a value of T
   becomes ok. Errors are their own kind of type, so nothing is ambiguous, except when T is an error
   too: then ok and err stay written. Returns 1 for err, 2 for ok, 0 when it does not convert. */
static int convertible(TypeId from, TypeId to);
static int result_wrap(TypeId from, TypeId to) {
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_RESULT) return 0;
	if (is_error_kind(t->a)) return 0;
	if (is_error_kind(from)) return convertible(from, t->b) ? 1 : 0;
	return convertible(from, t->a) ? 2 : 0;
}

/* an error type anywhere inside: *mut <error>, ?<error>; the error is already reported */
static int type_has_bad(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_BAD: return 1;
	case TY_PTR: case TY_ARRAY: case TY_OPT: case TY_SLICE: case TY_FIXED: return type_has_bad(ty->a);
	case TY_MAP: case TY_RESULT: return type_has_bad(ty->a) || type_has_bad(ty->b);
	default: return 0;
	}
}

static int convertible(TypeId from, TypeId to) {
	if (from == to) return 1;
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_NEVER || f->kind == TY_BAD || t->kind == TY_BAD) return 1;
	if (type_is_num(from) && type_is_num(to)) return widen_ok(from, to);
	if ((f->flags & TF_VARIANT) && f->a == to) return 1;
	if (t->kind == TY_ERRSET && ((f->flags & TF_ERROR) || f->kind == TY_ERRSET)) return errset_contains(to, from);
	if (t->kind == TY_OPT) { if (f->kind == TY_NONE_LIT) return 1; return convertible(from, t->a); }
	if (t->kind == TY_RESULT) return result_wrap(from, to) != 0 || types.v[t->b].kind == TY_BAD;   /* an error side that failed: reported at the signature */
	if (f->kind == TY_STRING && t->kind == TY_STR) return 1;
	if (f->kind == TY_ARRAY && t->kind == TY_SLICE && f->a == t->a) return 1;   /* a fresh header over the same buffer */
	if (f->kind == TY_PTR && t->kind == TY_PTR && f->a == t->a && f->b && !t->b) return 1;
	return type_has_bad(from) || type_has_bad(to);   /* *mut <error>: reported already, no second error */
}

static int coerce(u32 n, TypeId from, TypeId to, u32 tok) {
	if (to == NONE || from == to) return 1;
	if (convertible(from, to)) {
		if (types.v[from].kind != TY_NEVER && types.v[from].kind != TY_BAD && types.v[to].kind != TY_BAD) node_conv[n] = to;
		return 1;
	}
	Type *f = &types.v[from], *t = &types.v[to];
	if (type_is_num(from) && type_is_num(to))
		error_at(tok, "%s to %s %s: write %s(%s), which checks the conversion and panics when it does not fit; #cast(%s, value) converts without the check, #bitcast reinterprets bits", type_str(from), type_str(to), type_is_float(from) && type_is_int(to) ? "loses precision" : "may lose information", type_str(to), arg_text(n), type_str(to));
	else if (f->kind == TY_PTR && t->kind == TY_PTR && f->a == t->a && !f->b && t->b) error_at(tok, "*T does not convert to *mut T");
	else if (type_is_int(from) && t->kind == TY_UNION) error_at(tok, "%s does not convert to %s", type_str(from), type_str(to));
	else if (t->kind == TY_ERRSET && (f->flags & TF_ERROR)) error_at(tok, "%s is not in %s", type_str(from), type_str(to));
	else if (t->kind == TY_RESULT && is_error_kind(from) && !is_error_kind(t->a)) error_at(tok, "%s is not in %s", type_str(from), type_str(t->b));
	else if (t->kind == TY_RESULT && is_error_kind(t->a) && f->kind != TY_RESULT) error_at(tok, "%s has an error on both sides, write ok(...) or err(...)", type_str(to));
	else if (f->kind == TY_NONE_LIT) error_at(tok, "none needs an optional type, not %s", type_str(to));
	else if (t->kind == TY_STR && (f->kind == TY_ARRAY || f->kind == TY_SLICE || f->kind == TY_FIXED) && f->a == T_U8_ID)
		error_at(tok, "expected Str, found %s: write Str.from_bytes(%s)", type_str(from), arg_text(n));
	else if ((f->kind == TY_STR || f->kind == TY_STRING) && t->kind == TY_ARRAY && t->a == T_U8_ID)
		error_at(tok, "expected Array(u8), found %s: write clone(%s.as_bytes())", type_str(from), arg_text(n));
	else if (f->kind == TY_SLICE && t->kind == TY_ARRAY && f->a == t->a)
		error_at(tok, "expected %s, found %s: clone(%s) makes an Array, resize(&mut a, n) shortens one", type_str(to), type_str(from), arg_text(n));
	else error_at(tok, "expected %s, found %s", type_str(to), type_str(from));
	return 0;
}

static int fits(u64 v, TypeId t, int neg) {
	if (type_is_float(t)) return 1;
	int bits = type_bits(t);
	if (type_is_signed(t)) {
		if (neg) return bits == 64 ? v <= (1ull << 63) : v <= (1ull << (bits - 1));
		return bits == 64 ? v <= (u64)INT64_MAX : v < (1ull << (bits - 1));
	}
	if (neg) return v == 0;
	return bits == 64 ? 1 : v < (1ull << bits);
}

static TypeId lit_target(TypeId exp) {
	if (exp == NONE) return NONE;
	if (types.v[exp].kind == TY_OPT) exp = types.v[exp].a;
	return type_is_num(exp) ? exp : NONE;
}

static TypeId check_int_lit(u32 n, TypeId exp, int neg) {
	u64 v = nums.v[NA(n)];
	TypeId t = lit_target(exp);
	if (t == NONE) t = T_INT_ID;
	if (!fits(v, t, neg)) error_at(NT(n), "%s%llu does not fit %s", neg ? "-" : "", (unsigned long long)v, type_str(t));
	return set_type(n, t);
}

/* ---- folding untyped constants ---- */

__extension__ typedef __int128 i128;
typedef struct { double d; i128 i; } CVal;

static int cint_ok(i128 v) { return v >= -((i128)1 << 63) && v <= (((i128)1 << 64) - 1); }
static void cprint(char *buf, i128 v) {
	u64 m = (u64)(v < 0 ? -v : v);
	snprintf(buf, 32, "%s%llu", v < 0 ? "-" : "", (unsigned long long)m);
}
/* a float constant must be finite and fit its type */
static int float_fits(double d, TypeId t) {
	if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308) return 0;
	/* 3.4028235677973366e38 is the midpoint past the largest f32: it and beyond round to infinity */
	return types.v[t].kind != TY_F32 || (d < 3.4028235677973366e38 && d > -3.4028235677973366e38);
}

/* Evaluate an untyped constant in the domain of its type: floats (fl) or integers.
   Returns 0 ok, 1 not foldable (the ordinary check reports it), 2 error reported. */
static int const_eval(u32 n, int fl, TypeId t, CVal *r) {
	switch (NK(n)) {
	case N_INT: {
		u64 v = nums.v[NA(n)];
		if (fl) r->d = (double)v; else r->i = (i128)v;
		return 0;
	}
	case N_FLOAT:
		if (!fl) return 1;
		memcpy(&r->d, &nums.v[NA(n)], 8);
		return 0;
	case N_UN: {
		CVal a;
		int s = const_eval(NA(n), fl, t, &a);
		if (s) return s;
		if (NX(n) == T_MINUS) { if (fl) r->d = -a.d; else r->i = -a.i; return 0; }
		if (fl) return 1;
		/* ~ keeps the width of an unsigned type: ~0 is the largest u8 for u8 */
		r->i = type_is_signed(t) ? ~a.i : (~a.i & (type_bits(t) == 64 ? (i128)UINT64_MAX : (((i128)1 << type_bits(t)) - 1)));
		return 0;
	}
	case N_BIN: {
		int op = NX(n);
		CVal a, b;
		int s = const_eval(NA(n), fl, t, &a);
		if (s) return s;
		s = const_eval(NB(n), op == T_SHL || op == T_SHR ? 0 : fl, t, &b);
		if (s) return s;
		if (fl) {
			switch (op) {
			case T_PLUS: r->d = a.d + b.d; break;
			case T_MINUS: r->d = a.d - b.d; break;
			case T_STAR: r->d = a.d * b.d; break;
			case T_SLASH: r->d = a.d / b.d; break;
			default: return 1;
			}
			/* 1.0 / 0.0 is infinity at run time, as it always was: not folded */
			return float_fits(r->d, T_F64_ID) ? 0 : 1;
		}
		i128 v = 0;
		switch (op) {
		case T_PLUS: v = a.i + b.i; break;
		case T_MINUS: v = a.i - b.i; break;
		case T_STAR: {
			u64 ua = (u64)(a.i < 0 ? -a.i : a.i), ub = (u64)(b.i < 0 ? -b.i : b.i);
			if (ua && ub > UINT64_MAX / ua) { error_at(NT(n), "constant overflows 64 bits"); return 2; }
			v = a.i * b.i; break;
		}
		case T_SLASH: case T_PERCENT:
			if (b.i == 0) { error_at(NT(n), "division by zero in a constant"); return 2; }
			v = op == T_SLASH ? a.i / b.i : a.i % b.i; break;
		case T_AMP: v = a.i & b.i; break;
		case T_PIPE: v = a.i | b.i; break;
		case T_CARET: v = a.i ^ b.i; break;
		case T_SHL: case T_SHR:
			if (b.i < 0 || b.i > 63) { error_at(NT(n), "a shift count must be 0 to 63"); return 2; }
			v = op == T_SHL ? a.i * ((i128)1 << (int)b.i) : a.i >> (int)b.i;
			if (op == T_SHL && a.i != 0 && (v / ((i128)1 << (int)b.i)) != a.i) { error_at(NT(n), "constant overflows 64 bits"); return 2; }
			break;
		}
		if (!cint_ok(v)) { error_at(NT(n), "constant overflows 64 bits"); return 2; }
		r->i = v;
		return 0;
	}
	}
	return 1;
}

/* A constant expression made only of literals folds to one value of the type its context
   asks for (a number type), else f64 if it has a float literal, else int. The value must
   fit that type. gen emits the folded value instead of the operations. */
static int fold_const(u32 n, TypeId exp, TypeId *out) {
	if (!is_lit(n)) return 0;
	if (NK(n) == N_UN && NX(n) == T_MINUS && (NK(NA(n)) == N_INT || NK(NA(n)) == N_FLOAT)) return 0;
	TypeId t = lit_target(exp);
	int has_float = lit_has_float(n);
	if (t == NONE || (has_float && !type_is_float(t))) t = has_float ? T_F64_ID : T_INT_ID;
	int fl = type_is_float(t);
	CVal v;
	int s = const_eval(n, fl, t, &v);
	if (s == 1) return 0;
	if (s == 0) {
		char buf[32];
		if (fl) {
			if (!float_fits(v.d, t)) { snprintf(buf, sizeof buf, "%g", v.d); error_at(NT(n), "%s does not fit %s", buf, type_str(t)); s = 2; }
			else if (types.v[t].kind == TY_F32) v.d = (double)(float)v.d;
		} else if (!fits((u64)(v.i < 0 ? -v.i : v.i), t, v.i < 0)) {
			cprint(buf, v.i);
			error_at(NT(n), "%s does not fit %s", buf, type_str(t));
			s = 2;
		}
	}
	u64 bits = 0;
	if (s == 0) { if (fl) memcpy(&bits, &v.d, 8); else bits = (u64)(i64)v.i; }
	vpush(nums, bits);
	node_aux[n] = nums.n - 1;
	node_cfl[n] |= C_FOLD;
	*out = set_type(n, t);
	return 1;
}

/* an index that names the same element every time it is read: a number, or a binding that cannot be set */
static int same_index(u32 a, u32 b) {
	if (NK(a) != NK(b)) return 0;
	if (NK(a) == N_INT) return nums.v[NA(a)] == nums.v[NA(b)];
	if (NK(a) != N_IDENT || node_ref[a] != node_ref[b] || node_ref[a] == NONE || (node_cfl[a] & C_BUILTIN)) return 0;
	Decl *d = &decls.v[node_ref[a]];
	return (d->kind == D_LOCAL || d->kind == D_PARAM || d->kind == D_STATIC) && !(d->flags & DF_MUT);
}

/* the receiver of a rewritten x[i], without the &mut or mut that index_mut adds */
static u32 index_recv(u32 call) {
	u32 r = NA(call);
	if ((NK(r) == N_ADDR || NK(r) == N_MARK) && (node_cfl[r] & C_USERIDX)) r = NA(r);
	return r;
}

/* ---- narrowings end at writes that may change the narrowed place ---- */

/* a place as its root binding and the steps out from it; cross[i]: step i reads through a pointer,
   tail: the place itself is what a pointer points at. root NONE: reached from a value, not a binding */
typedef struct { u32 root, n; u32 step[24]; u8 cross[24]; u8 tail; } PSteps;

static int place_steps(u32 x, PSteps *s) {
	u32 tmp[24]; u8 cr[24]; u32 k = 0;
	s->tail = 0; s->root = NONE;
	for (;;) {
		if (k == 24) return 0;
		int kind = NK(x);
		if (kind == N_IDENT || kind == N_QUAL) {
			if (node_ref[x] != NONE && !(node_cfl[x] & C_BUILTIN) && node_ref[x] < decls.n) s->root = node_ref[x];
			break;
		}
		if (kind == N_FIELDX) { tmp[k] = x; cr[k++] = (node_cfl[x] & (C_AUTODEREF | C_NARROW_PTR)) != 0; x = NA(x); continue; }
		if (kind == N_INDEX) {
			int bk = types.v[node_type[NA(x)]].kind;
			tmp[k] = x; cr[k++] = bk == TY_PTR || bk == TY_SLICE; x = NA(x); continue;
		}
		if (kind == N_DEREF && (node_cfl[x] & C_USERIDX) && (NK(NA(x)) == N_DOTCALL)) {
			u32 r = index_recv(NA(x));
			tmp[k] = x; cr[k++] = types.v[node_type[r]].kind == TY_PTR; x = r; continue;
		}
		if (kind == N_DEREF) { if (k == 0) s->tail = 1; else cr[k - 1] = 1; x = NA(x); continue; }
		/* a call's result or another value: whatever it points into may be anywhere */
		if (k == 0) s->tail = 1; else cr[k - 1] = 1;
		break;
	}
	s->n = k;
	for (u32 i = 0; i < k; i++) { s->step[i] = tmp[k - 1 - i]; s->cross[i] = cr[k - 1 - i]; }
	return 1;
}

/* 0: the steps name different parts, 1: they may name the same */
static int step_may_meet(u32 a, u32 b) {
	if (NK(a) != NK(b)) return 1;
	if (NK(a) == N_FIELDX) return TOKSTR(NT(a)) == TOKSTR(NT(b));
	u32 ia, ib;
	if (NK(a) == N_INDEX) { ia = NB(a); ib = NB(b); }
	else if (NK(a) == N_DEREF && NK(NA(a)) == N_DOTCALL && NK(NA(b)) == N_DOTCALL && extra.v[NB(NA(a))] == 1 && extra.v[NB(NA(b))] == 1) { ia = extra.v[NB(NA(a)) + 1]; ib = extra.v[NB(NA(b)) + 1]; }
	else return 1;
	if (NK(ia) == N_INT && NK(ib) == N_INT) return nums.v[NA(ia)] == nums.v[NA(ib)];
	return 1;
}

static int crosses_after(PSteps *s, int k) {
	if (s->tail) return 1;
	for (u32 i = k + 1; i < s->n; i++) if (s->cross[i]) return 1;
	return 0;
}

/* a pointer may reach the place: it lies behind one, or in a global let mut or a local whose address was kept */
static int psteps_reachable(PSteps *s) {
	if (s->root == NONE || crosses_after(s, -1)) return 1;
	Decl *d = &decls.v[s->root];
	return (d->kind == D_STATIC && (d->flags & DF_MUT)) || (d->flags & DF_ALIASED);
}

/* a write to a t (mut: may write inside it; deep: and through what it points at) may change a u.
   wr: these bytes may be the u's; pal: memory behind a pointer may be; hal: a container's buffer may be */
static int type_reaches(TypeId t, TypeId u, int wr, int mut, int deep, int pal, int hal, int depth) {
	static u32 seen[48];
	if (t == u || ((types.v[t].kind == TY_UNION || types.v[t].kind == TY_ERRSET) && type_strip_mut(t) == type_strip_mut(u))) return wr && mut;
	if (depth >= 48) return 1;
	u32 key = t << 3 | wr << 2 | mut << 1 | hal;
	for (int i = 0; i < depth; i++) if (seen[i] == key) return 0;   /* a recursive type: this way was tried */
	seen[depth] = key;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_PTR: return deep && ty->b && type_reaches(ty->a, u, pal, 1, deep, pal, pal, depth + 1);
	case TY_SLICE: return deep && type_reaches(ty->a, u, pal, 1, deep, pal, pal, depth + 1);
	case TY_ARRAY: case TY_POOL: return deep && mut && type_reaches(ty->a, u, hal, 1, deep, pal, hal, depth + 1);
	case TY_MAP: return deep && mut && (type_reaches(ty->a, u, hal, 1, deep, pal, hal, depth + 1) || type_reaches(ty->b, u, hal, 1, deep, pal, hal, depth + 1));
	case TY_FIXED: case TY_OPT: return type_reaches(ty->a, u, wr, mut, deep, pal, hal, depth + 1);
	case TY_RESULT: return type_reaches(ty->a, u, wr, mut, deep, pal, hal, depth + 1) || type_reaches(ty->b, u, wr, mut, deep, pal, hal, depth + 1);
	case TY_STRUCT: case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (type_reaches(tfields.v[types.v[t].fields + i].type, u, wr, mut, deep, pal, hal, depth + 1)) return 1;
		return 0;
	}
	return 0;
}

/* t can hold a pointer (any: also a read-only one): as a value (wr), or in a slot written through a *mut it holds */
static int holds_ptr(TypeId t, int wr, int any, int depth) {
	static u32 seen[48];
	if (depth >= 48) return 1;
	u32 key = t << 1 | wr;
	for (int i = 0; i < depth; i++) if (seen[i] == key) return 0;
	seen[depth] = key;
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_PTR: return (wr && (ty->b || any)) || (ty->b && holds_ptr(ty->a, 1, any, depth + 1));
	case TY_SLICE: return wr || holds_ptr(ty->a, 1, any, depth + 1);
	case TY_ARRAY: case TY_FIXED: case TY_POOL: case TY_OPT: return holds_ptr(ty->a, wr, any, depth + 1);
	case TY_MAP: case TY_RESULT: return holds_ptr(ty->a, wr, any, depth + 1) || holds_ptr(ty->b, wr, any, depth + 1);
	case TY_STRUCT: case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (holds_ptr(tfields.v[types.v[t].fields + i].type, wr, any, depth + 1)) return 1;
		return 0;
	}
	return 0;
}

static TypeId step_base(u32 st) {
	TypeId t = node_type[NK(st) == N_DEREF ? index_recv(NA(st)) : NA(st)];
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	return type_strip_mut(t);
}

/* the parts after the last pointer read name different fields of the same type: they cannot overlap */
static int psteps_apart(PSteps *a, PSteps *b) {
	if (a->tail || b->tail) return 0;
	int la = -1, lb = -1;
	for (u32 i = 0; i < a->n; i++) if (a->cross[i]) la = (int)i;
	for (u32 i = 0; i < b->n; i++) if (b->cross[i]) lb = (int)i;
	if (la < 0 || lb < 0 || step_base(a->step[la]) != step_base(b->step[lb])) return 0;
	for (u32 i = (u32)la, j = (u32)lb; i < a->n && j < b->n; i++, j++) if (!step_may_meet(a->step[i], b->step[j])) return 1;
	return 0;
}

static void narrow_kill(Narrow *w, u32 tok) {
	if (w->dead != NONE) return;
	w->dead = tok; w->dead_ev = ++narrow_ev;
}

/* a write of place x: set (deep 0) or &mut (deep 1, the taker may write through what x holds) */
static void narrow_write(u32 x, int deep, u32 tok) {
	if (!narrows.n || !reach) return;
	PSteps ws;
	if (!place_steps(x, &ws)) { for (u32 i = 0; i < narrows.n; i++) narrow_kill(&narrows.v[i], tok); return; }
	int wreach = psteps_reachable(&ws);
	u32 wl = ws.n ? ws.step[ws.n - 1] : x;
	TypeId wt = node_type[x];
	for (u32 i = 0; i < narrows.n; i++) {
		Narrow *w = &narrows.v[i];
		if (w->dead != NONE) continue;
		PSteps ps;
		if (!place_steps(w->place, &ps)) { narrow_kill(w, tok); continue; }
		if (w->via_ptr) ps.tail = 1;
		int preach = psteps_reachable(&ps), bytes, inside = 0;
		if (ws.root != NONE && ws.root == ps.root) {
			u32 m = ws.n < ps.n ? ws.n : ps.n, j = 0;
			while (j < m && step_may_meet(ws.step[j], ps.step[j])) j++;
			if (j == m && ws.n <= ps.n) {
				/* x is the place or holds it; the place itself typed as the variant keeps it */
				if (!(ws.n == ps.n && (node_cfl[wl] & C_NARROW))) narrow_kill(w, tok);
				continue;
			}
			/* parted at step j, or x is inside the payload: only a pointer read after that leads back */
			inside = j == m;
			bytes = inside ? crosses_after(&ws, (int)ps.n) && preach
			               : (crosses_after(&ws, (int)j) && preach) || (crosses_after(&ps, (int)j) && wreach);
		} else bytes = (crosses_after(&ws, -1) && preach) || (crosses_after(&ps, -1) && wreach);
		if (bytes && psteps_apart(&ws, &ps)) bytes = 0;
		if (!bytes && !(deep && preach)) continue;
		if (type_reaches(wt, w->u, bytes, 1, deep, preach, preach && wreach && !inside, 0)) narrow_kill(w, tok);
	}
}

/* a pointer into x was kept: its binding may be reached through it from now on */
static void narrow_alias_root(u32 x) {
	PSteps s;
	if (place_steps(x, &s) && s.root != NONE && !crosses_after(&s, -1) && decls.v[s.root].kind != D_STATIC) decls.v[s.root].flags |= DF_ALIASED;
}

static int is_ctor_call(u32 n) {
	return (NK(n) == N_CALL || NK(n) == N_DOTCALL) && NK(NA(n)) == N_TYPEREF && !(node_cfl[n] & C_USERIDX);
}

static int is_direct_arg(u32 a) {
	u32 c = narrow_call_node;
	if (c == NONE) return 0;
	if (NK(c) == N_DOTCALL && NA(c) == a) return 1;
	u32 rec = NB(c), na = extra.v[rec];
	for (u32 i = 0; i < na; i++) { u32 x = extra.v[rec + 1 + i]; if (x == a || (NK(x) == N_NAMED && NA(x) == a)) return 1; }
	return 0;
}

/* after a call: the callee may write what its arguments reach through *mut, and a global let mut */
static void narrow_call(u32 n) {
	if ((NK(n) != N_CALL && NK(n) != N_DOTCALL) || is_ctor_call(n)) return;   /* rewritten into a cast, say */
	u32 args[64], na = 0;
	if (NK(n) == N_DOTCALL) args[na++] = NA(n);
	u32 rec = NB(n), cnt = extra.v[rec];
	for (u32 i = 0; i < cnt && na < 64; i++) { u32 x = extra.v[rec + 1 + i]; args[na++] = NK(x) == N_NAMED ? NA(x) : x; }
	int user = !(node_cfl[n] & (C_BUILTIN | C_USERIDX)) || (node_cfl[n] & C_BLOCKCALL);
	for (u32 i = 0; i < na; i++) if (types.v[node_type[args[i]]].kind == TY_FNPTR) user = 1;
	/* a place lent to the callee stays reachable when the result or another argument can keep a pointer */
	int keep = holds_ptr(node_type[n], 1, 1, 0);
	for (u32 j = 0; j < na && !keep; j++) if (holds_ptr(node_type[args[j]], 0, 1, 0)) keep = 1;
	for (u32 i = 0; i < na && keep; i++) {
		u32 a = args[i];
		if (NK(a) == N_ADDR && !((node_cfl[a] & C_USERIDX) && !(NF(a) & F_RECVMUT))) narrow_alias_root(NA(a));
		else if (is_place(a) && (node_cfl[a] & (C_ADDR | C_DOTREF))) narrow_alias_root(a);
	}
	if (!narrows.n || !reach) return;
	for (u32 i = 0; i < narrows.n; i++) {
		Narrow *w = &narrows.v[i];
		if (w->dead != NONE) continue;
		PSteps ps;
		if (!place_steps(w->place, &ps)) { narrow_kill(w, NT(n)); continue; }
		if (w->via_ptr) ps.tail = 1;
		if (!psteps_reachable(&ps)) continue;
		if ((node_cfl[n] & C_BLOCKCALL) || (user && (ps.root == NONE || decls.v[ps.root].kind == D_STATIC))) { narrow_kill(w, NT(n)); continue; }
		for (u32 j = 0; j < na; j++) {
			u32 a = args[j];
			if (NK(a) == N_ADDR && (NF(a) & F_MUT)) continue;   /* seen as a write when it was taken */
			if (type_reaches(node_type[a], w->u, 0, 0, 1, 1, 1, 0)) { narrow_kill(w, NT(n)); break; }
		}
	}
}

static void narrow_dead_error(u32 at, Narrow *w, const char *more);
/* at the end of a loop: a write in it reaches the reads before it, in the next round */
static void narrow_loop_end(u32 ev0) {
	for (u32 i = 0; i < narrows.n; i++) {
		Narrow *w = &narrows.v[i];
		if (w->dead == NONE || w->dead_ev <= ev0 || w->read_ev <= ev0) continue;
		narrow_dead_error(w->read, w, ", later in the loop");
		w->read_ev = 0;
	}
}

/* a narrowed place as written, for the error */
static void narrow_text(u32 n, char *b, size_t cap) {
	size_t l = strlen(b);
	if (l + 1 >= cap) return;
	switch (NK(n)) {
	case N_IDENT: snprintf(b + l, cap - l, "%s", str_of(NA(n))); return;
	case N_FIELDX: narrow_text(NA(n), b, cap); l = strlen(b); snprintf(b + l, cap - l, ".%s", str_of(TOKSTR(NT(n)))); return;
	case N_INDEX: case N_DEREF: {
		u32 base = NA(n), ix = NB(n);
		if (NK(n) == N_DEREF && !(node_cfl[n] & C_USERIDX)) { snprintf(b + l, cap - l, "*"); narrow_text(base, b, cap); return; }
		if (NK(n) == N_DEREF) { if (NK(base) != N_DOTCALL) break; ix = extra.v[NB(base) + 1]; base = index_recv(base); }
		narrow_text(base, b, cap); l = strlen(b);
		if (NK(ix) == N_INT) snprintf(b + l, cap - l, "[%llu]", (unsigned long long)nums.v[NA(ix)]);
		else if (NK(ix) == N_IDENT) snprintf(b + l, cap - l, "[%s]", str_of(NA(ix)));
		else snprintf(b + l, cap - l, "[...]");
		return;
	}
	}
	snprintf(b + l, cap - l, "%s", arg_text(n));
}

static void narrow_dead_error(u32 at, Narrow *w, const char *more) {
	char buf[200] = "";
	u32 line, col; tok_pos(w->dead, &line, &col);
	narrow_text(w->place, buf, sizeof buf);
	error_at(at, "%s may have changed since `as %s` (written at line %u%s): match it again", buf, type_str(w->vt), line, more);
}

static void narrow_lookup(u32 n) {
	for (u32 i = narrows.n; i-- > 0;) {
		Narrow *w = &narrows.v[i];
		u32 a = n, b = w->place;
		int same = 1;
		for (;;) {
			if (NK(a) != NK(b)) { same = 0; break; }
			if (NK(a) == N_IDENT) { same = node_ref[a] == node_ref[b] && node_ref[a] != NONE; break; }
			if (NK(a) == N_FIELDX) { if (TOKSTR(NT(a)) != TOKSTR(NT(b))) { same = 0; break; } a = NA(a); b = NA(b); continue; }
			if (NK(a) == N_INDEX) { if (!same_index(NB(a), NB(b))) { same = 0; break; } a = NA(a); b = NA(b); continue; }
			if (NK(a) == N_DEREF && (node_cfl[a] & node_cfl[b] & C_USERIDX)) {   /* x[i] on a Pool or a user type: *index(x, i) */
				u32 ca = NA(a), cb = NA(b);
				if (NK(ca) != N_DOTCALL || NK(cb) != N_DOTCALL || extra.v[NB(ca)] != 1 || extra.v[NB(cb)] != 1 ||
				    !same_index(extra.v[NB(ca) + 1], extra.v[NB(cb) + 1])) { same = 0; break; }
				a = index_recv(ca); b = index_recv(cb); continue;
			}
			same = 0; break;
		}
		if (!same || (w->via_ptr && (NK(n) == N_INDEX || NK(n) == N_DEREF))) continue;   /* gen narrows an element in place only */
		if (n == narrow_scrut) return;
		/* a dead narrowing leaves the whole enum; reaching into its payload names the write */
		if (w->dead != NONE) { narrow_dead_node = n; narrow_dead_at = i; return; }
		w->read = NT(n); w->read_ev = ++narrow_ev;
		node_type[n] = w->via_ptr ? type_ptr(w->vt, w->ptr_mut) : w->vt;
		node_cfl[n] |= C_NARROW | (w->via_ptr ? C_NARROW_PTR : 0);
		/* field accesses keep their field offset in the low bits */
		node_aux[n] = (NK(n) == N_FIELDX ? (node_aux[n] & 0xFFFFFu) : 0) | (w->off << 20);
		return;
	}
}

static void use_place(u32 n) {
	if (suppress_use) return;
	int ex; u32 p = place_path(n, &ex);
	if (p != NONE) path_use(p, ex, NT(n));
}

static TypeId static_type(u32 d);

/* the *fn type of a plain function's signature */
static TypeId fnptr_of_fn(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	TypeId pt[64]; u8 own[64];
	u32 np = s->np > 64 ? 64 : s->np;
	for (u32 i = 0; i < np; i++) { pt[i] = sparams.v[s->pstart + i].type; own[i] = sparams.v[s->pstart + i].own ? 1 : 0; }
	return fnptr_intern(np, pt, own, s->ret);
}

/* a function's name used as a value: its address, of type *fn(...). Only a plain function has one. */
static TypeId fn_value(u32 n, u32 d) {
	mark_fn_used(d);
	Decl *dd = &decls.v[d];
	const char *why = NULL;
	if (dd->kind == D_EXTERN) why = "%s is an extern: a C function has no address here";
	else if (dd->flags & DF_BUILTIN) why = "%s is a builtin function, call it";
	else if (dd->flags & DF_INLINE) why = "%s is an inline function and has no address";
	else if (dd->flags & DF_GENERIC) why = "%s is generic: write a function that calls one instance";
	else if (sigs.v[dd->aux].is_unsafe) why = "%s is unsafe: a call through a pointer could not carry the mark";
	if (why) { error_at(NT(n), why, str_of(dd->name)); return set_type(n, T_BAD_ID); }
	node_ref[n] = d;
	node_cfl[n] |= C_FNADDR;
	return set_type(n, fnptr_of_fn(d));
}

/* A use of a static. One declared without a type from a number literal (or literals joined by
   arithmetic) is an untyped constant: like the literal itself it takes the type its use asks for, and
   is folded there. So math::PI is an f32 where an f32 is wanted. */
static TypeId static_use(u32 n, u32 d, TypeId exp) {
	TypeId t = static_type(d);
	Decl *dd = &decls.v[d];
	node_ref[n] = d;
	u32 init = NA(dd->node);
	TypeId want = exp != NONE ? lit_target(exp) : NONE;
	if ((dd->flags & DF_RO) && NB(dd->node) == NONE && want != NONE && want != t && type_is_num(t) && is_lit(init)) {
		int fl = type_is_float(want);
		CVal v;
		if (!(lit_has_float(init) && !fl) && const_eval(init, fl, want, &v) == 0) {
			char buf[32];
			if (fl) {
				if (!float_fits(v.d, want)) { snprintf(buf, sizeof buf, "%g", v.d); error_at(NT(n), "%s does not fit %s", buf, type_str(want)); }
				else if (types.v[want].kind == TY_F32) v.d = (double)(float)v.d;
			} else if (!fits((u64)(v.i < 0 ? -v.i : v.i), want, v.i < 0)) {
				cprint(buf, v.i);
				error_at(NT(n), "%s does not fit %s", buf, type_str(want));
			}
			u64 bits = 0;
			if (fl) memcpy(&bits, &v.d, 8); else bits = (u64)(i64)v.i;
			vpush(nums, bits);
			node_aux[n] = nums.n - 1;
			node_cfl[n] |= C_FOLD;
			return set_type(n, want);
		}
	}
	if ((dd->flags & DF_RO) || !global_ok) { node_cfl[n] |= C_RO; t = type_strip_mut(t); }
	else node_cfl[n] &= ~C_RO;   /* a peek may have checked it unmarked first */
	set_type(n, t);
	narrow_lookup(n);
	return node_type[n];
}

/* a bare name neither a local nor the module's: none, a use's, or an error. Out of check_ident's way */
static COLD TypeId ident_missing(u32 n, TypeId exp) {
	StrId name = NA(n);
	if (name == S_none) {
		node_cfl[n] |= C_BUILTIN; node_ref[n] = BI_NONE_V;
		if (exp != NONE && types.v[exp].kind == TY_OPT) return set_type(n, exp);
		return set_type(n, T_NONELIT_ID);
	}
	if (!strcmp(str_of(name), "null")) { error_at(NT(n), "there is no null: write none for an optional"); return set_type(n, T_BAD_ID); }
	for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) { error_at(NT(n), "%s is a builtin function, call it", str_of(name)); return set_type(n, T_BAD_ID); }
	int d = parsed_use ? use_lookup(cur_mod, name, NT(n)) : -1;
	if (d < 0) { error_at(NT(n), "unknown name %s%s", str_of(name), did_you_mean(name, NEAR_VALUE, cur_mod)); return set_type(n, T_BAD_ID); }
	node_ref[n] = (u32)d;
	if (decls.v[d].kind == D_STATIC) return static_use(n, (u32)d, exp);
	if (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN) return fn_value(n, (u32)d);
	error_at(NT(n), "%s is a type", str_of(name));
	return set_type(n, T_BAD_ID);
}

static inline __attribute__((always_inline)) TypeId check_ident(u32 n, TypeId exp) {
	StrId name = NA(n);
	int d = lookup_local(name);
	if (d < 0) d = module_lookup(cur_mod, name);
	if (d < 0) return ident_missing(n, exp);
	node_ref[n] = (u32)d;
	Decl *dd = &decls.v[d];
	switch (dd->kind) {
	case D_LOCAL: case D_PARAM: {
		if (types.v[dd->type].kind == TY_BLOCK) { error_at(NT(n), "%s is a #block and cannot be stored", str_of(name)); return set_type(n, T_BAD_ID); }
		TypeId t = dd->type;
		if (dd->flags & DF_RO) { node_cfl[n] |= C_RO; t = type_strip_mut(t); }
		set_type(n, t);
		narrow_lookup(n);
		use_place(n);
		return node_type[n];
	}
	case D_STATIC: return static_use(n, (u32)d, exp);
	case D_FN: case D_EXTERN: return fn_value(n, (u32)d);
	case D_TYPE: error_at(NT(n), "%s is a type", str_of(name)); break;
	case D_IMPORT: error_at(NT(n), "%s is a module, write %s::name", str_of(name), str_of(name)); break;
	}
	return set_type(n, T_BAD_ID);
}

/* a private field of a struct is visible only in the module that declares the struct
   (for a generic instance, the module of the generic declaration) */
static int field_visible(TypeId t, int idx, u32 tok) {
	TField *f = &tfields.v[types.v[t].fields + idx];
	u32 d = types.v[t].decl;
	if (!f->priv || d == NONE || decls.v[d].mod == cur_mod) return 1;
	error_at(tok, "%s is private to module %s", str_of(f->name), mod_shown(decls.v[d].mod));
	return 0;
}

static TypeId check_field(u32 n) {
	/* the base is not read as a whole: the field's own path decides what is checked */
	int sup = suppress_use;
	suppress_use = 1;
	TypeId bt = check_expr(NA(n), NONE);
	suppress_use = sup;
	if (types.v[bt].kind == TY_PTR) use_place(NA(n));
	int ro = (node_cfl[NA(n)] & C_RO) != 0;
	if (types.v[bt].kind == TY_PTR) {
		node_cfl[n] |= C_AUTODEREF;
		if (!types.v[bt].b) ro = 1;
		bt = types.v[bt].a;
	}
	StrId f = TOKSTR(NT(n));
	u32 off = 0;
	TypeId ft = NONE;
	if (types.v[bt].kind == TY_ARRAY || types.v[bt].kind == TY_MAP || types.v[bt].kind == TY_SLICE) type_seed_fields(bt);   /* the prelude's private fields; a Slice's are public */
	Type *b = &types.v[bt];
	if (b->kind == TY_STRUCT || b->kind == TY_STR || b->kind == TY_STRING || b->kind == TY_ARRAY || b->kind == TY_MAP || b->kind == TY_SLICE) {
		int idx = -1;
		ft = tfield_type(bt, f, &off, &idx);
		if (ft != NONE && b->kind != TY_STRUCT && b->kind != TY_SLICE && (f == S_len || f == S_cap || f == S_ptr)) {
			/* the prelude's private fields are the names of its functions */
			const char *x = arg_text(NA(n));
			error_at(NT(n), "%s is a function: write %s.%s() or %s(%s)", str_of(f), x, str_of(f), str_of(f), x);
			return set_type(n, T_BAD_ID);
		}
		if (ft != NONE && !field_visible(bt, idx, NT(n))) return set_type(n, T_BAD_ID);
	}
	if (b->kind == TY_BAD) return set_type(n, T_BAD_ID);
	if (ft == NONE) {
		if (b->kind == TY_UNION && NA(n) == narrow_dead_node && narrow_dead_at < narrows.n) narrow_dead_error(NT(n), &narrows.v[narrow_dead_at], "");
		else if (b->kind == TY_UNION) error_at(NT(n), "%s is an enum; match it with if x as %s.{ ... } first", type_str(bt), type_str(bt));
		else if (b->kind == TY_OPT) error_at(NT(n), "%s has no field %s: unwrap it first, if let v = x { v.%s }", type_str(bt), str_of(f), str_of(f));
		else error_at(NT(n), "%s has no field %s%s", type_str(bt), str_of(f), near_field(bt, f));
		return set_type(n, T_BAD_ID);
	}
	node_aux[n] = off;
	if (ro) { node_cfl[n] |= C_RO; ft = type_strip_mut(ft); }
	set_type(n, ft);
	narrow_lookup(n);
	if (!(node_cfl[n] & C_AUTODEREF)) use_place(n);
	return node_type[n];
}


/* ---- user-type indexing: x[i] is *index(&x, i), or *index_mut(&mut x, i) when written ---- */

/* set while a place is typed that is about to be written: by set, &mut, for mut.
   check_expr clears it on every node that is not a step along a place. */
static int write_ctx;

static u32 mk_node(int kind, int flags, int aux, u32 tok, u32 a, u32 b) {
	Node nd = {(u8)kind, (u8)flags, (uint16_t)aux, tok, a, b};
	vpush(nodes, nd);
	sema_tables_grow();
	return nodes.n - 1;
}

/* a name token for a call the checker writes itself; it points at the source position of `like` */
static u32 synth_tok(u32 like, const char *name) {
	Tok t = toks.v[like];
	t.kind = T_IDENT;
	vpush(toks, t);
	vpush(tok_val, intern_c(name));
	return toks.n - 1;
}

/* recv.name(args...) */
static u32 mk_dotcall(u32 like, const char *name, u32 recv, const u32 *args, u32 nargs) {
	u32 rec = extra.n;
	vpush(extra, nargs);
	for (u32 i = 0; i < nargs; i++) vpush(extra, args[i]);
	u32 c = mk_node(N_DOTCALL, 0, 0, synth_tok(like, name), recv, rec);
	node_cfl[c] |= C_USERIDX;   /* found by lookup_fn_overload */
	return c;
}

/* the receiver for a write: &mut x for a value, mut p for a pointer */
static u32 mk_mut_recv(u32 tok, u32 base, TypeId bt) {
	u32 m = types.v[bt].kind == TY_PTR ? mk_node(N_MARK, 0, MARK_MUT, tok, base, 0) : mk_node(N_ADDR, F_MUT, 0, tok, base, 0);
	node_cfl[m] |= C_USERIDX;
	return m;
}

static int is_user_type(TypeId t) {
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	return types.v[t].kind == TY_STRUCT || types.v[t].kind == TY_UNION;
}

static TypeId check_expr(u32 n, TypeId exp);
static u32 lookup_fn_for_dot(StrId name, TypeId recv_t);
static u32 lookup_fn_overload(StrId name, TypeId recv_t);

/* rewrites the index node n into a deref of a call of index or index_mut, then checks it */
static TypeId index_by_call(u32 n, TypeId bt, int w) {
	u32 base = NA(n), idx = NB(n), tok = NT(n);
	int sup = suppress_use;
	TypeId ub = types.v[bt].kind == TY_PTR ? types.v[bt].a : bt;
	const char *fn = w ? "index_mut" : "index";
	if (lookup_fn_overload(intern_c(fn), bt) == NONE) {
		if (w && lookup_fn_overload(intern_c("index"), bt) != NONE)
			error_at(tok, "%s has index but no index_mut, so it cannot be written through [ ]", type_str(ub));
		else
			error_at(tok, "%s cannot be indexed: it has no %s function, in this module or in its own", type_str(ub), fn);
		suppress_use = 0; check_value(idx, NONE, MV_BORROW); suppress_use = sup;
		return set_type(n, T_BAD_ID);
	}
	u32 recv = w ? mk_mut_recv(tok, base, bt) : base;
	u32 call = mk_dotcall(tok, fn, recv, &idx, 1);
	NK(n) = N_DEREF; NA(n) = call; NB(n) = 0;
	node_cfl[n] |= C_USERIDX;
	suppress_use = sup;
	return check_expr(n, NONE);
}

static TypeId check_index(u32 n) {
	int w = write_ctx;
	int sup = suppress_use;
	TypeId bt = check_expr(NA(n), NONE);
	write_ctx = 0;
	TypeId ub = types.v[bt].kind == TY_PTR ? types.v[bt].a : bt;
	if (is_user_type(bt) || types.v[ub].kind == TY_POOL) return index_by_call(n, bt, w);   /* Pool's index is a builtin fn in std/pool.pmr */
	suppress_use = 0;
	if (types.v[ub].kind == TY_MAP) {
		/* m[k]: the key is checked like put's */
		TypeId kt = types.v[ub].a;
		check_value(NB(n), kt, MV_BORROW);
		suppress_use = sup;
	} else {
		TypeId it = check_value(NB(n), NONE, MV_BORROW);
		suppress_use = sup;
		if (!type_is_int(it) && types.v[it].kind != TY_BAD) error_at(NT(NB(n)), "an index must be an integer, not %s", type_str(it));
		else coerce(NB(n), it, T_INT_ID, NT(NB(n)));
		if (type_is_int(it) && !widen_ok(it, T_INT_ID)) node_conv[NB(n)] = NONE; /* u64 indexes are fine */
	}
	if ((types.v[ub].kind == TY_ARRAY || types.v[ub].kind == TY_SLICE || types.v[ub].kind == TY_FIXED) &&
		NK(NB(n)) == N_UN && NX(NB(n)) == T_MINUS && NK(NA(NB(n))) == N_INT && nums.v[NA(NA(NB(n)))] != 0)
		error_at(NT(NB(n)), "negative indexes do not count from the end: write xs[len(xs) - 1] for the last element");
	int ro = (node_cfl[NA(n)] & C_RO) != 0;
	if (types.v[bt].kind == TY_PTR) { if (!types.v[bt].b) ro = 1; bt = types.v[bt].a; node_cfl[n] |= C_AUTODEREF; }
	TypeId et;
	switch (types.v[bt].kind) {
	case TY_ARRAY: case TY_SLICE: et = types.v[bt].a; break;
	case TY_MAP: et = types.v[bt].b; break;
	case TY_FIXED:
		et = types.v[bt].a;
		/* a constant index is checked now */
		if (NK(NB(n)) == N_INT && nums.v[NA(NB(n))] >= types.v[bt].b) error_at(NT(NB(n)), "index %llu is out of range for %s", (unsigned long long)nums.v[NA(NB(n))], type_str(bt));
		break;
	case TY_STR: case TY_STRING:
		/* a Str is UTF-8, so a byte is asked for by name */
		error_at(NT(n), "a Str is not indexed: s.byte(i) for a byte, for c in s.chars() for the code points");
		et = T_U8_ID; break;
	case TY_BAD: return set_type(n, T_BAD_ID);
	default: error_at(NT(n), "%s cannot be indexed", type_str(bt)); return set_type(n, T_BAD_ID);
	}
	if (ro) { node_cfl[n] |= C_RO; et = type_strip_mut(et); }
	set_type(n, et);
	narrow_lookup(n);
	return node_type[n];
}

/* a builtin container argument; want_mut: needs &mut c or mut p. Returns the container type. */
static int cont_more;   /* the call being checked has arguments after the container: the hint shows ", ..." */
static u32 dot_recv = NONE;   /* the receiver of the dot-call being checked: a hint on it keeps the dot form */
/* "write f(&mut x, ...)" or, for a dot-call's receiver, "write mut x.f(...)", which serves a value and a pointer; mark: "&mut" or "mut" */
static COLD const char *mark_hint(u32 a, const char *fname, const char *mark, int more) {
	static char buf[400];
	if (a == dot_recv) {
		/* a call that a further call goes on from: the parentheses keep the mut on this one, (mut x.f()).g() */
		u32 lo = NONE, hi = NONE; int chained = 0;
		span_of(a, &lo, &hi);
		if (hi != NONE && hi + 3 < toks.n && toks.v[hi + 1].kind == T_DOT && toks.v[hi + 3].kind == T_LPAREN) {
			int depth = 0;
			for (u32 t = hi + 3; t < toks.n && toks.v[t].kind != T_EOF; t++) {
				int k = toks.v[t].kind;
				if (k == T_LPAREN || k == T_LBRACK) depth++;
				else if ((k == T_RPAREN || k == T_RBRACK) && --depth == 0) { chained = t + 1 < toks.n && toks.v[t + 1].kind == T_DOT; break; }
			}
		}
		if (NK(a) == N_DOTCALL) snprintf(buf, sizeof buf, "write (mut %s).%s(%s)", arg_text(a), fname, more ? "..." : "");   /* the mark goes on the call that gives the receiver */
		else if (chained) snprintf(buf, sizeof buf, "write (mut %s.%s(%s))", arg_text(a), fname, more ? "..." : "");
		else snprintf(buf, sizeof buf, "write mut %s.%s(%s)", arg_text(a), fname, more ? "..." : "");
	}
	else snprintf(buf, sizeof buf, "write %s(%s %s%s)", fname, mark, arg_text(a), more ? ", ..." : "");
	return buf;
}
/* mut x.f() on a value x: the receiver is &mut x. The node becomes that address; x is checked again under it */
static COLD void recv_mut_addr(u32 a) {
	nodes.v[a].kind = N_ADDR; nodes.v[a].flags = F_MUT | F_RECVMUT | (NF(a) & F_UNSAFEFN); nodes.v[a].aux = 0;   /* #unsafe mut g.f() keeps its mark */
}
/* was a written mut x.f(): its call's receiver carries the moved mark, so the *mut it gives may be passed on */
static COLD int chain_marked(u32 a) {
	u32 x = a;
	while (NK(x) == N_FIELDX || NK(x) == N_INDEX) x = NA(x);
	if (NK(x) != N_DOTCALL) return 0;
	u32 r = NA(x);
	return (NK(r) == N_MARK || NK(r) == N_ADDR) && (NF(r) & F_RECVMUT);
}
/* a mut mark where the function only reads */
static COLD void mut_unneeded(u32 a, const char *fname) {
	if (NF(a) & F_RECVMUT) error_at(NT(a), "%s only reads %s: drop the mut", fname, arg_text(NA(a)));
	else error_at(NT(a), "nothing to mutate");
}

static TypeId check_container_arg(u32 a, int want_mut, const char *fname) {
	int more = cont_more;   /* before the argument is checked: a call inside it sets its own */
	if (want_mut) {
		if (NK(a) == N_ADDR && (NF(a) & F_MUT)) { TypeId t = check_expr(a, NONE); return types.v[t].kind == TY_PTR ? types.v[t].a : T_BAD_ID; }
		if (NK(a) == N_MARK && NX(a) == MARK_MUT) {
			if (NF(a) & F_RECVMUT) write_ctx = 1;   /* mut g[i].f(): a user type's g[i] is index_mut */
			TypeId t = check_expr(NA(a), NONE);
			set_type(a, t);
			if (types.v[t].kind != TY_PTR && (NF(a) & F_RECVMUT)) { recv_mut_addr(a); return check_container_arg(a, want_mut, fname); }
			if ((NF(a) & F_RECVMUT) && types.v[t].kind == TY_PTR && !types.v[t].b) { error_at(NT(a), "%s is %s, read-only: take *mut to write through it", arg_text(NA(a)), type_str(t)); return T_BAD_ID; }
			if (types.v[t].kind != TY_PTR || !types.v[t].b) { if (types.v[t].kind != TY_BAD) error_at(NT(a), "%s is not a *mut pointer, write &mut %s", type_str(t), arg_text(a)); return T_BAD_ID; }
			return types.v[t].a;
		}
		TypeId t = check_expr(a, NONE);
		if (types.v[t].kind == TY_PTR && types.v[t].b && chain_marked(a)) return types.v[t].a;   /* mut g.row_mut(1).push(5) */
		if (types.v[t].kind != TY_BAD && chain_marked(a)) error_at(NT(a), "%s writes what this call gives, a temporary: bind it, let mut v = ..., then mut v.%s(...)", fname, fname);
		else if (types.v[t].kind == TY_PTR) error_at(NT(a), "%s takes *mut %s, %s", fname, type_str(types.v[t].a), mark_hint(a, fname, "mut", more));
		else if (types.v[t].kind != TY_BAD) error_at(NT(a), "%s takes *mut %s, %s", fname, type_str(t), mark_hint(a, fname, "&mut", more));
		return types.v[t].kind == TY_PTR ? types.v[t].a : t;
	}
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) { mut_unneeded(a, fname); TypeId t = check_expr(NA(a), NONE); set_type(a, t); return types.v[t].kind == TY_PTR ? types.v[t].a : t; }
	if (NK(a) == N_ADDR && (NF(a) & F_MUT)) {   /* the place without the &mut, which would fail again on a let */
		error_at(NT(a), "nothing to mutate: a value is passed, write %s", arg_text(a));
		TypeId t = check_expr(NA(a), NONE); set_type(a, T_BAD_ID); return t;
	}
	TypeId t = check_expr(a, NONE);
	if (types.v[t].kind == TY_PTR) return types.v[t].a;
	node_cfl[a] |= C_ADDR;
	if (!is_place(a)) {
		node_cfl[a] |= C_TEMP;
		if (type_is_own(t) && NK(a) != N_MARK) error_at(NT(a), "result not consumed");
	}
	return t;
}

/* ---- calls ---- */

static u32 *call_args;   /* scratch: argument nodes of the call being checked */
static u32 call_nargs;
static VEC(u32) argbuf;

static void gather_args(u32 n, u32 recv) {
	argbuf.n = 0;
	if (recv != NONE) vpush(argbuf, recv);
	u32 rec = NB(n);
	u32 na = extra.v[rec];
	for (u32 i = 0; i < na; i++) vpush(argbuf, extra.v[rec + 1 + i]);
	call_args = argbuf.v; call_nargs = argbuf.n;
}

/* after an error: check the remaining arguments for their own errors. Each check may gather the
   arguments of a nested call into argbuf (and move it), so work from a copy. */
static void check_args_loose(u32 from, int skip_blocks) {
	u32 n = call_nargs, *c = xrealloc(NULL, (n + 1) * sizeof *c);
	if (n) memcpy(c, call_args, n * sizeof *c);
	for (u32 i = from; i < n; i++) {
		u32 a = NK(c[i]) == N_NAMED ? NA(c[i]) : c[i];   /* x = v of a broken call: the value, not a second error */
		if (!skip_blocks || NK(a) != N_BLOCKEXPR) check_expr(a, NONE);
	}
	free(c);
}

/* the element type a Slice view of a source type has: an Array, a [N]T, a Slice, and bytes for Str and String */
static TypeId slice_elem_of(TypeId src) {
	Type *t = &types.v[src];
	switch (t->kind) {
	case TY_ARRAY: case TY_FIXED: case TY_SLICE: return t->a;
	case TY_STR: case TY_STRING: return T_U8_ID;
	}
	return NONE;
}

/* an Array, [N]T, String or Str (or a pointer to one) where *Slice(T) or *mut Slice(T) is wanted: the argument is
   marked to be converted (gen makes the slice header). 0 when src is not such a source, nothing reported. */
static int slice_conv(u32 a, TypeId src, TypeId pt, const char *fname) {
	TypeId P = types.v[pt].a, et = slice_elem_of(src);
	if (types.v[P].kind != TY_SLICE || types.v[src].kind == TY_SLICE || et == NONE || et != types.v[P].a) return 0;
	if (type_is_own(et)) error_at(NT(a), "no slice of own elements: %s is own", type_str(et));
	else if (types.v[pt].b && types.v[src].kind == TY_STR) error_at(NT(a), "%s takes *mut [u8], a Str is read-only", fname);
	else node_conv[a] = pt;
	return 1;
}

/* the pointee of a pointer parameter as the messages spell it: [T] for a Slice(T), as in *[T] */
static const char *ptee(TypeId P) {
	if (types.v[P].kind != TY_SLICE) return type_str(P);
	static __thread char bufs[4][256]; static __thread int bi;
	char *r = bufs[bi++ & 3];
	snprintf(r, 256, "[%s]", type_str(types.v[P].a));
	return r;
}

static void check_ptr_arg(u32 a, TypeId pt, const char *fname) {
	TypeId P = types.v[pt].a; int m = types.v[pt].b != 0;
	if (NK(a) == N_MARK && NX(a) == MARK_OWN) { error_at(NT(a), "%s only borrows this argument, drop the own", fname); }
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) {
		if (NF(a) & F_RECVMUT) write_ctx = 1;   /* mut g[i].f(): a user type's g[i] is index_mut */
		TypeId t = check_expr(NA(a), NONE);
		set_type(a, t);
		if (types.v[t].kind != TY_PTR) {
			if (NF(a) & F_RECVMUT) {
				if (!m) { mut_unneeded(a, fname); return; }
				if (NK(NA(a)) == N_DOTCALL) { error_at(NT(a), "%s writes what %s gives, a temporary: mark that call, write (mut %s).%s(...)", fname, str_of(TOKSTR(NT(NA(a)))), arg_text(NA(a)), fname); return; }
				recv_mut_addr(a); check_ptr_arg(a, pt, fname); return;
			}
			const char *nm = NK(NA(a)) == N_IDENT ? str_of(NA(NA(a))) : "x";
			if (types.v[t].kind != TY_BAD) error_at(NT(a), "%s is not a pointer, write &mut %s", nm, nm);
			return;
		}
		if (!m) { mut_unneeded(a, fname); return; }
		if (!types.v[t].b) { error_at(NT(a), "%s is read-only; declare it let mut, or take *mut", type_str(t)); return; }
		if (slice_conv(a, types.v[t].a, pt, fname)) return;
		coerce(a, t, pt, NT(a));
		return;
	}
	if (NK(a) == N_ADDR && (NF(a) & F_MUT) && !m) {   /* the place without the &mut, which would fail again on a let */
		error_at(NT(a), "%s takes *%s, not *mut: write &%s", fname, ptee(P), arg_text(a));
		check_expr(NA(a), NONE); set_type(a, T_BAD_ID);
		return;
	}
	TypeId t = check_expr(a, NK(a) == N_ARRAYLIT || (NK(a) == N_ADDR && NK(NA(a)) == N_ARRAYLIT) ? pt : NONE);
	if (NK(a) == N_ADDR) {
		if (m && !(NF(a) & F_MUT)) { error_at(NT(a), "%s takes *mut %s, write &mut %s", fname, ptee(P), arg_text(a)); return; }
		if (types.v[t].kind == TY_PTR && slice_conv(a, types.v[t].a, pt, fname)) return;
		coerce(a, t, pt, NT(a));
		return;
	}
	if (types.v[t].kind == TY_PTR) {
		if (m) {
			if (types.v[t].b && chain_marked(a)) coerce(a, t, pt, NT(a));   /* bump(mut a.at_mut(0)): the mut covers the pointer the chain gives */
			else if (types.v[t].b) error_at(NT(a), "%s takes *mut %s, %s", fname, ptee(P), mark_hint(a, fname, "mut", a == dot_recv));
			else if (node_cfl[a] & C_RO) {
				u32 r = place_root(a);
				if (r != NONE) error_at(NT(a), "%s is read-only; declare it let mut to write through it", str_of(decls.v[r].name));
				else error_at(NT(a), "this pointer is reached through a read-only value");
			} else coerce(a, t, pt, NT(a));
			return;
		}
		if (slice_conv(a, types.v[t].a, pt, fname)) return;
		coerce(a, t, pt, NT(a));
		return;
	}
	if (m) {
		/* (mut xs.slice(0, 2)).fill(0): a writable view is a pointer and a length, its temporary is passed like a place */
		if (t == P && types.v[t].kind == TY_SLICE && chain_marked(a) && !(node_cfl[a] & C_RO)) { node_cfl[a] |= C_ADDR | C_TEMP; return; }
		if (types.v[t].kind != TY_BAD && chain_marked(a)) error_at(NT(a), "%s writes what this call gives, a temporary: bind it, let mut v = ..., then mut v.%s(...)", fname, fname);
		else if (types.v[t].kind != TY_BAD) error_at(NT(a), "%s takes *mut %s, %s", fname, ptee(P), mark_hint(a, fname, "&mut", a == dot_recv));
		return;
	}
	if (slice_conv(a, t, pt, fname)) {
		node_cfl[a] |= C_ADDR;
		if (!is_place(a)) node_cfl[a] |= C_TEMP;
		return;
	}
	if (t != P && types.v[t].kind != TY_BAD) {
		/* a String passed where *Str is wanted, or a variant where *Enum is: not a place of the right type */
		if (types.v[P].kind == TY_SLICE) error_at(NT(a), "expected %s: an Array, a [N]T or a slice of %s, found %s", type_str(pt), type_str(types.v[P].a), type_str(t));
		else error_at(NT(a), "expected %s or a %s, found %s", type_str(pt), ptee(P), type_str(t));
		return;
	}
	node_cfl[a] |= C_ADDR;
	if (!is_place(a)) {
		node_cfl[a] |= C_TEMP;
		if (type_is_own(t)) error_at(NT(a), "result not consumed");
	}
}

/* match call_args to sig params; returns the extra index of the resolved list */
static int args_no_block;   /* check_args found a #block function called without its block: the call has no value */
/* f() without the block it takes; s.chars().len() is counting code points, which chars_count does */
static COLD void missing_block(u32 n, const char *fname) {
	u32 lo = NONE, hi = NONE;
	span_of(n, &lo, &hi);
	if (hi != NONE && hi + 1 < toks.n && toks.v[hi + 1].kind == T_LPAREN) {   /* f() has no token inside its parentheses */
		int depth = 0;
		for (u32 t = hi + 1; t < toks.n && toks.v[t].kind != T_EOF; t++) {
			if (toks.v[t].kind == T_LPAREN) depth++;
			else if (toks.v[t].kind == T_RPAREN && --depth == 0) { hi = t; break; }
		}
	}
	int then_len = hi != NONE && hi + 2 < toks.n && toks.v[hi + 1].kind == T_DOT && !strcmp(str_of(TOKSTR(hi + 2)), "len");
	if (then_len && !strcmp(fname, "chars")) error_at(NT(n), "chars is a loop, not an Array: s.chars_count() counts the code points");
	else if (then_len) error_at(NT(n), "%s is a loop, not an Array: count in for x in %s(...) { }", fname, fname);
	else error_at(NT(n), "%s takes a block: for x in %s(...) { }, or %s(..., { x => ... })", fname, fname, fname);
}

static u32 check_args(u32 n, u32 sig_id, const char *fname, int block_from_for) {
	Sig s = sigs.v[sig_id];
	u32 res[64]; u32 np = s.np > 64 ? 64 : s.np;
	for (u32 i = 0; i < np; i++) res[i] = NONE;
	u32 pos = 0;
	int named_seen = 0, bad_name = 0;
	for (u32 i = 0; i < call_nargs; i++) {
		u32 a = call_args[i];
		if (NK(a) == N_NAMED) {
			named_seen = 1;
			StrId nm = TOKSTR(NT(a));
			u32 j;
			for (j = 0; j < np; j++) if (sparams.v[s.pstart + j].name == nm) break;
			if (j == np) { error_at(NT(a), "%s has no parameter %s%s", fname, str_of(nm), near_param(sig_id, nm)); bad_name = 1; continue; }
			if (res[j] != NONE) { error_at(NT(a), "%s passed twice", str_of(nm)); continue; }
			res[j] = NA(a);
			continue;
		}
		if (named_seen) { error_at(NT(a), "positional arguments come before named ones"); continue; }
		while (pos < np && types.v[sparams.v[s.pstart + pos].type].kind == TY_BLOCK && NK(a) != N_BLOCKEXPR && 0) pos++;
		if (pos >= np) { error_at(NT(a), "too many arguments to %s", fname); break; }
		if (sparams.v[s.pstart + pos].def != NONE) { error_at(NT(a), "%s has a default, pass it by name", str_of(sparams.v[s.pstart + pos].name)); pos++; continue; }
		res[pos++] = a;
	}
	for (u32 j = 0; j < np; j++) {
		SigParam *sp = &sparams.v[s.pstart + j];
		TypeId pt = sp->type;
		if (types.v[pt].kind == TY_BLOCK && j == np - 1 && block_from_for) { res[j] = for_block_body; continue; }
		if (res[j] == NONE) {
			if (sp->def != NONE) { res[j] = sp->def; continue; }
			if (bad_name) {}   /* a misnamed one is the one missing */
			else if (types.v[pt].kind == TY_BLOCK && j == np - 1) { missing_block(n, fname); args_no_block = 1; }
			else error_at(NT(n), "missing argument %s to %s", str_of(sp->name), fname);
			continue;
		}
		u32 a = res[j];
		if (types.v[pt].kind == TY_BLOCK) {
			/* a #block parameter passed on to another inline function */
			if (NK(a) == N_IDENT) {
				int bd = lookup_local(NA(a));
				if (bd >= 0 && types.v[decls.v[bd].type].kind == TY_BLOCK) {
					TypeId have = decls.v[bd].type;
					int same = types.v[have].count == types.v[pt].count && types.v[have].b == types.v[pt].b;
					for (u32 k = 0; same && k < types.v[pt].count; k++) {
						TField x = tfields.v[types.v[have].fields + k], y = tfields.v[types.v[pt].fields + k];
						same = x.type == y.type && x.offset == y.offset;
					}
					if (!same) error_at(NT(a), "%s is a #block of a different shape than %s takes", str_of(NA(a)), fname);
					node_ref[a] = (u32)bd;
					set_type(a, pt);
					continue;
				}
			}
			if (NK(a) != N_BLOCKEXPR) { error_at(NT(a), "%s takes a block here: { x => ... }", fname); check_expr(a, NONE); continue; }
			u32 rec = NA(a);
			u32 bnp = extra.v[rec];
			if (bnp != types.v[pt].count) error_at(NT(a), "the block takes %u parameters, not %u", types.v[pt].count, bnp);
			int own_block = 0;
			for (u32 k = 0; k < types.v[pt].count; k++) if (tfields.v[types.v[pt].fields + k].offset && type_is_own(tfields.v[types.v[pt].fields + k].type)) own_block = 1;
			int breakable = (sig_block_loops(sig_id) >> j) & 1;
			u32 drec = extra.n;
			for (u32 k = 0; k < bnp; k++) vpush(extra, NONE);
			block_src_flags = args_fresh_flags(res, j);
			check_block_body(&extra.v[rec + 1], bnp < types.v[pt].count ? bnp : types.v[pt].count, extra.v[rec + 1 + bnp], pt, 1, own_block, breakable, NT(a), drec);
			node_aux[a] = drec;
			set_type(a, pt);
			continue;
		}
		if (types.v[pt].kind == TY_PTR) { check_ptr_arg(a, pt, fname); continue; }
		if (NK(a) == N_MARK && NX(a) == MARK_MUT) { error_at(NT(a), "nothing to mutate"); check_expr(NA(a), NONE); continue; }
		if (NK(a) == N_ADDR) { error_at(NT(a), "%s takes %s by value, write %s", fname, type_str(pt), arg_text(a)); check_expr(NA(a), NONE); set_type(a, T_BAD_ID); continue; }
		if (j < np && a == sp->def) continue; /* defaults are checked with the signature */
		/* an own parameter is the callee's to write, so the caller always marks it, like &mut */
		int marked = NK(a) == N_MARK && NX(a) == MARK_OWN;
		/* a temporary given to own x: T of a function returning T comes back, so nothing is given up: x.a().b() */
		int returns = j == 0 && pt == s.ret && !is_place(a);
		if (sp->own && !marked && !returns && type_is_own(pt) && !is_place(a) && !(decls.v[s.decl].flags & DF_BUILTIN))   /* the mark is for an own value: a plain one is copied, nothing changes hands */
			error_at(NT(a), "%s takes %s by own, write %s(own %s)", fname, str_of(sp->name), fname, NK(a) == N_IDENT ? str_of(NA(a)) : "...");
		/* no escape check: where the callee puts the value is not visible here, the debug depth check sees the store */
		TypeId t = check_value(a, pt, type_is_own(pt) ? MV_MOVE : MV_BORROW);
		u32 av = marked ? NA(a) : a;   /* a plain value handed to own x is a writable copy: not one that reaches through a read-only *mut */
		if (sp->own && (node_cfl[av] & C_RO) && (types.v[t].flags & TF_HAS_MUT) && is_place(av))
			error_at(NT(a), "read-only value cannot be passed by own: %s holds a *mut that %s could write through", type_str(t), fname);
	}
	u32 rec = extra.n;
	for (u32 j = 0; j < np; j++) vpush(extra, res[j]);
	return rec;
}

static TypeId check_builtin(u32 n, int bi, TypeId exp);
static TypeId ctor_written = NONE;   /* the type of the constructor call being checked: with_cap and with_len build it */
static TypeId check_constructor(u32 n, u32 tyref, TypeId exp);

static int fn_takes_type(u32 d, TypeId t);

/* a function of this module wins a dot-call only if it takes the receiver's type: regex::find(*Regex)
   does not hide str::find(Str). The receiver type's own module is next; a local function taking
   something else is still the last resort, so its argument error names it. */
/* An op_ function the keyed lookup missed, for a call written as op_x(a) or a.op_x(): the one taking a slice
   when a converts to one, else the module's only function of that name, whose arguments are then checked as
   usual. -1 when neither; a plain function named op_ is found this way whatever its first parameter. */
static COLD int op_fallback(u32 mod, StrId name, TypeId recv_t) {
	TypeId t = recv_t;
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	int k = types.v[t].kind;
	if (k == TY_ARRAY || k == TY_FIXED || k == TY_STR || k == TY_STRING) {
		int d = module_lookup(mod, op_key(name, S_Slice));
		if (d >= 0) return d;
	}
	if (name == S_op_to_json) return -1;   /* a different type's hook must not hide a struct default */
	int found = -1;
	for (u32 d = 0; d < decls.n; d++) {
		Decl *dd = &decls.v[d];
		if (dd->name != name || dd->mod != mod || dd->kind != D_FN || (dd->flags & DF_INSTANCE)) continue;
		if (found >= 0) return -1;
		found = (int)d;
	}
	return found;
}

static u32 lookup_fn_for_dot(StrId name, TypeId recv_t) {
	StrId plain = name;
	int op = is_op_name(name);
	if (op) name = op_key(name, type_nominal(recv_t));
	TypeId t = recv_t;
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	int local = module_lookup(cur_mod, name);
	if (local >= 0 && decls.v[local].kind != D_FN && decls.v[local].kind != D_EXTERN) local = -1;
	if (types.v[t].decl != NONE && !(local >= 0 && fn_takes_type((u32)local, t))) {
		u32 m = decls.v[types.v[t].decl].mod;
		int d = module_lookup(m, name);
		if (d >= 0 && (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN) && (decls.v[d].flags & DF_PUB)) return (u32)d;
	}
	if (local < 0 && !op && types.v[t].kind == TY_FIXED && prelude_array_mod != NONE) {   /* a [N]T passes as a slice: e.ptr(), e.contains(x) */
		int d = module_lookup(prelude_array_mod, name);
		if (d >= 0 && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB)) return (u32)d;
	}
	if (local < 0 && !op && types.v[t].kind == TY_STRING && types.v[T_STR_ID].decl != NONE) {   /* a String passes as a Str: t.trim(), t.byte(i) */
		int d = module_lookup(decls.v[types.v[T_STR_ID].decl].mod, name);
		if (d >= 0 && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB)) return (u32)d;
	}
	if (local < 0 && op) local = op_fallback(cur_mod, plain, recv_t);
	return local >= 0 ? (u32)local : NONE;
}

/* index, index_mut, each, each_mut are found like a dot-call finds a function, but a function in
   this module counts only if it takes the type, and a type from another module is looked up in
   that module first: a module's own `index` for its own type does not hide Pool's. */
/* does function d take the nominal type t as its first parameter, by value or through a pointer?
   A first parameter named by a type parameter takes anything. */
/* the type name function d's first parameter is spelled with, Bag for b: *mut Bag; NONE for none */
static StrId fn_first_type_name(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return NONE;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) != N_TY_NAME) return NONE;
	return extra.v[NB(pn) + 1];
}
static int fn_takes_type(u32 d, TypeId t) {
	StrId first = fn_first_type_name(d);
	if (first == NONE) return 0;
	u32 prec = decl_tparams(d, NULL);
	if (prec != NONE) for (u32 i = 0; i < extra.v[prec]; i++) if (extra.v[prec + 1 + i] == first) return 1;
	return types.v[t].name == first;
}

static u32 lookup_fn_overload(StrId name, TypeId recv_t) {
	TypeId t = recv_t;
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	if (is_op_name(name)) {
		if (types.v[t].kind == TY_STRING) t = T_STR_ID;   /* a String passes as a Str: Str's operators serve it */
		name = op_key(name, type_nominal(t));
	}
	u32 tmod = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
	int d;
	if (tmod != NONE && tmod != cur_mod) {
		d = module_lookup(tmod, name);
		if (d >= 0 && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB)) return (u32)d;
	}
	d = module_lookup(cur_mod, name);
	if (d >= 0 && decls.v[d].kind == D_FN && fn_takes_type((u32)d, t)) return (u32)d;
	return NONE;
}

/* the function a dot-call node names */
static u32 lookup_for_call(u32 call, StrId name, TypeId recv_t) {
	return (node_cfl[call] & C_USERIDX) ? lookup_fn_overload(name, recv_t) : lookup_fn_for_dot(name, recv_t);
}

/* a peek checks the place once, so it must say whether the place is going to be written:
   an index node on a user type is rewritten by the first check, to index or to index_mut */
static TypeId recv_type_peek_w(u32 r, int w) {
	/* the receiver's type without checking twice: check it once, args are checked later */
	if (NK(r) == N_MARK) { w |= (NF(r) & F_RECVMUT) != 0; r = NA(r); }   /* mut g[i].f(): written */
	if (NK(r) == N_ADDR) { w |= (NF(r) & F_MUT) != 0; r = NA(r); }
	int sup = suppress_use; suppress_use = 1;
	write_ctx = w;
	TypeId t = check_expr(r, NONE);
	write_ctx = 0;
	suppress_use = sup;
	return t;
}
static TypeId recv_type_peek(u32 r) { return recv_type_peek_w(r, 0); }

/* calls between inline functions, to reject cycles: they would expand forever */
static VecU32 inline_edges;   /* pairs: caller decl, callee decl */

/* ---- inference of type arguments ---- */

/* the type an argument will have, without consuming anything yet */
static TypeId peek_arg_w(u32 a, int w);
static TypeId peek_arg(u32 a) { return peek_arg_w(a, 0); }
static TypeId peek_arg_w(u32 a, int w) {
	switch (NK(a)) {
	case N_NAMED: return peek_arg_w(NA(a), w);
	case N_MARK: return peek_arg_w(NA(a), w);
	case N_ADDR: { TypeId in = peek_arg_w(NA(a), (NF(a) & F_MUT) != 0); return in == NONE ? NONE : type_ptr(in, (NF(a) & F_MUT) != 0); }
	case N_INT: return T_INT_ID;
	case N_FLOAT: return T_F64_ID;
	case N_BLOCKEXPR: return NONE;
	}
	if (is_lit(a)) return lit_has_float(a) ? T_F64_ID : T_INT_ID;
	int sup = suppress_use; suppress_use = 1;
	write_ctx = w;
	TypeId t = check_expr(a, NONE);
	write_ctx = 0;
	suppress_use = sup;
	return t;
}

/* binds type parameters in pattern p so that p matches the actual type a */
static void unify(TypeId p, TypeId a, TypeId *bound) {
	if (p == NONE || a == NONE || types.v[a].kind == TY_BAD || types.v[a].kind == TY_NEVER) return;
	Type *pt = &types.v[p], *at = &types.v[a];
	switch (pt->kind) {
	case TY_TPARAM:
		if (bound[pt->a] == NONE && at->kind != TY_NONE_LIT) bound[pt->a] = decay(a);
		return;
	case TY_PTR: unify(pt->a, at->kind == TY_PTR ? at->a : a, bound); return;   /* *T also takes a T place */
	case TY_OPT: unify(pt->a, at->kind == TY_OPT ? at->a : a, bound); return;   /* a T lifts into ?T */
	case TY_ARRAY: case TY_POOL: case TY_HANDLE: case TY_THREAD: case TY_CHANNEL: if (at->kind == pt->kind) unify(pt->a, at->a, bound); return;
	case TY_MAP: case TY_RESULT: if (at->kind == pt->kind) { unify(pt->a, at->a, bound); unify(pt->b, at->b, bound); } return;
	case TY_FIXED: if (at->kind == TY_FIXED && at->b == pt->b) unify(pt->a, at->a, bound); return;
	case TY_FNPTR:
		if (at->kind == TY_FNPTR && at->count == pt->count) {
			for (u32 i = 0; i < pt->count; i++) unify(tfields.v[pt->fields + i].type, tfields.v[at->fields + i].type, bound);
			unify(pt->b, at->b, bound);
		}
		return;
	case TY_SLICE: { TypeId e = slice_elem_of(a); if (e != NONE) unify(pt->a, e, bound); return; }   /* *[T] takes an Array, [N]T, Slice, Str or String */
	case TY_STRUCT: case TY_UNION: {
		if (pt->targs == NONE) return;
		TypeId ai = (at->flags & TF_VARIANT) ? at->a : a;
		Type *it = &types.v[ai];
		if (it->decl != pt->decl || it->targs == NONE) return;
		u32 k = extra.v[pt->targs];
		for (u32 i = 0; i < k; i++) unify(extra.v[pt->targs + 1 + i], extra.v[it->targs + 1 + i], bound);
		return;
	}
	}
}

/* placeholders T0, T1, ... for a generic declaration's parameters */
static u32 placeholders(u32 d, TypeId *out) {
	u32 prec = decl_tparams(d, NULL);
	u32 np = extra.v[prec] > 16 ? 16 : extra.v[prec];
	for (u32 i = 0; i < np; i++) out[i] = type_tparam(i);
	return np;
}

static int all_bound(u32 d, const TypeId *bound, u32 np, u32 tok, const char *what) {
	u32 prec = decl_tparams(d, NULL);
	for (u32 i = 0; i < np; i++) if (bound[i] == NONE) {
		error_at(tok, "cannot infer %s for %s: no argument says what it is", str_of(extra.v[prec + 1 + i]), what);
		return 0;
	}
	return 1;
}

/* f[T, U](...): the written type arguments bind the type parameters in order, all of them; 0 after an error */
static int explicit_bound(u32 n, u32 d, TypeId *bound, u32 *pntp) {
	u32 rec = NB(n), at = rec + 1 + extra.v[rec];
	u32 nt = extra.v[at];
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	const char *fname = str_of(decls.v[d].name);
	if (nt != ntp) {
		error_at(NT(n), "%s takes %u type argument%s, got %u", fname, ntp, ntp == 1 ? "" : "s", nt);
		return 0;
	}
	int bad = 0;
	for (u32 i = 0; i < nt; i++) {
		bound[i] = resolve_type(extra.v[at + 1 + i]);
		if (types.v[bound[i]].kind == TY_BAD) bad = 1;
	}
	*pntp = ntp;
	return !bad;
}

/* type parameters a constructor call `Pool(Ship).make(8)` already binds, for infer_call to take once */
static TypeId ctor_seed[16];
static int ctor_seeded;

/* the type arguments a call of generic function d binds: the written ones, or those the arguments and the
   expected type decide; 0 after an error */
static int infer_bound(u32 n, u32 d, TypeId exp, TypeId *bound, u32 *pntp) {
	TypeId seed[16]; int seeded = ctor_seeded;
	memcpy(seed, ctor_seed, sizeof seed); ctor_seeded = 0;
	if (NF(n) & F_TARGS) return explicit_bound(n, d, bound, pntp);
	u32 node = decls.v[d].node, rec = NA(node);
	u32 ps = extra.v[rec], np = extra.v[rec + 1];
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	TEnv save = tenv; u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	tenv_set(decl_tparams(d, NULL), ph);
	/* the patterns only match arguments: a bad type in the signature is reported by the instance */
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0;
	TypeId pat[64];
	for (u32 i = 0; i < np && i < 64; i++) pat[i] = resolve_type(NA(extra.v[ps + i]));
	TypeId retpat = extra.v[rec + 2] != NONE ? resolve_type(extra.v[rec + 2]) : NONE;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod;
	/* match arguments to parameters as check_args does: positional first, then named */
	u32 res[64]; for (u32 i = 0; i < 64; i++) res[i] = NONE;
	u32 pos = 0;
	for (u32 i = 0; i < call_nargs; i++) {
		u32 a = call_args[i];
		if (NK(a) == N_NAMED) {
			for (u32 j = 0; j < np && j < 64; j++) if (TOKSTR(NT(extra.v[ps + j])) == TOKSTR(NT(a))) res[j] = NA(a);
		} else if (pos < np && pos < 64) res[pos++] = a;
	}
	for (u32 i = 0; i < 16; i++) bound[i] = seeded ? seed[i] : NONE;
	/* the u32 *call_args buffer is shared: peek_arg may check nested calls, so copy first */
	u32 args[64]; for (u32 j = 0; j < np && j < 64; j++) args[j] = res[j];
	/* a nested call in an argument refills the shared argument buffer: keep this call's */
	u32 keep[64], keep_n = call_nargs > 64 ? 64 : call_nargs;
	for (u32 i = 0; i < keep_n; i++) keep[i] = call_args[i];
	for (u32 j = 0; j < np && j < 64; j++) if (args[j] != NONE && types.v[pat[j]].kind != TY_BLOCK) unify(pat[j], peek_arg(args[j]), bound);
	argbuf.n = 0;
	for (u32 i = 0; i < keep_n; i++) vpush(argbuf, keep[i]);
	call_args = argbuf.v; call_nargs = argbuf.n;
	/* a parameter only the return type mentions comes from the type the context expects */
	if (exp != NONE) for (u32 i = 0; i < ntp; i++) if (bound[i] == NONE) { unify(retpat, exp, bound); break; }
	if (!all_bound(d, bound, ntp, NT(n), str_of(decls.v[d].name))) return 0;
	*pntp = ntp;
	return 1;
}

/* the instance a call of generic function d needs, from its arguments */
static u32 infer_call(u32 n, u32 d, TypeId exp) {
	TypeId bound[16]; u32 ntp;
	if (!infer_bound(n, d, exp, bound, &ntp)) return NONE;
	return instantiate_fn(d, bound, ntp, NT(n));
}

/* a constructor of a generic struct, or of a variant of a generic enum, without type
   arguments: Pair(a = 1, b = "x"), Tree.Leaf(5). The arguments decide the instance. */
static TypeId infer_constructor(u32 tyname, u32 d, u32 *cargs, u32 nargs, TypeId exp) {
	TypeId hint = exp;
	if (hint != NONE && types.v[hint].kind == TY_OPT) hint = types.v[hint].a;
	if (hint != NONE && (types.v[hint].flags & TF_VARIANT)) hint = types.v[hint].a;
	if (hint != NONE && types.v[hint].decl == d && types.v[hint].targs != NONE) {
		TypeId save = generic_hint; generic_hint = hint;
		TypeId t = resolve_type_name(tyname, 1);
		generic_hint = save;
		return t;
	}
	TypeId ph[16]; u32 ntp = placeholders(d, ph);
	u32 save_mod = cur_mod; cur_mod = decls.v[d].mod;
	int q = errors_quiet, dc = diag_collect, ne = n_errors;   /* a pattern: the instance reports a bad field type */
	errors_quiet = 1; diag_collect = 0;
	TypeId pinst = instantiate_type(d, ph, ntp, NT(tyname));
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	cur_mod = save_mod;
	/* the pattern of the constructed type: the instance, or its variant */
	TypeId pt = pinst;
	u32 rec = NB(tyname), nn = extra.v[rec];
	if (nn > 1) { pt = tfield_type(pinst, extra.v[rec + 2], NULL, NULL); if (pt == NONE) { error_at(NT(tyname), "%s has no variant %s", str_of(decls.v[d].name), str_of(extra.v[rec + 2])); return T_BAD_ID; } }
	TypeId bound[16]; for (u32 i = 0; i < 16; i++) bound[i] = NONE;
	u32 args[64]; u32 na = nargs > 64 ? 64 : nargs;
	for (u32 i = 0; i < na; i++) args[i] = cargs[i];
	type_layout(pt, NONE);
	for (u32 i = 0; i < na; i++) {
		u32 a = args[i];
		TypeId ft = NONE;
		if (NK(a) == N_NAMED) ft = tfield_type(pt, TOKSTR(NT(a)), NULL, NULL);
		else if (types.v[pt].count == 1 && i == 0) ft = tfields.v[types.v[pt].fields].type;
		if (ft != NONE) unify(ft, peek_arg(a), bound);
	}
	if (!all_bound(d, bound, ntp, NT(tyname), str_of(decls.v[d].name))) return T_BAD_ID;
	save_mod = cur_mod; cur_mod = decls.v[d].mod;
	TypeId inst = instantiate_type(d, bound, ntp, NT(tyname));
	cur_mod = save_mod;
	TypeId save = generic_hint; generic_hint = inst;
	TypeId t = resolve_type_name(tyname, 1);
	generic_hint = save;
	return t;
}

/* the declaration a type name's first segment names, if it is generic */
/* a bare generic type name a use brings in: the node becomes qualified, as if written so */
static COLD u32 generic_type_used(u32 tyname) {
	if (NA(tyname) != NONE) return NONE;
	int d = use_lookup(cur_mod, extra.v[NB(tyname) + 1], NONE);
	if (d < 0 || decls.v[d].kind != D_TYPE || !(decls.v[d].flags & DF_GENERIC)) return NONE;
	nodes.v[tyname].a = intern_c(mod_shown(decls.v[d].mod));
	return (u32)d;
}

static u32 generic_type_decl(u32 tyname) {
	if (NK(tyname) == N_TY_RESOLVED) return NONE;
	u32 rec = NB(tyname);
	if (extra.v[rec + 1 + extra.v[rec]] != 0) return NONE;   /* has type arguments */
	u32 mod = cur_mod;
	if (NA(tyname) != NONE && (mod = qual_module(cur_mod, NA(tyname))) == NONE) return NONE;
	int d = module_lookup(mod, extra.v[rec + 1]);
	if (d >= 0 && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_GENERIC)) return (u32)d;
	return d < 0 && parsed_use ? generic_type_used(tyname) : NONE;
}

static TypeId finish_user_call_in(u32 n, u32 d, TypeId exp) {
	mark_fn_used(d);
	int marked = in_unsafe;   /* the #unsafe mark, taken before inference peeks at nested calls */
	in_unsafe = 0;
	if ((NF(n) & F_TARGS) && !(decls.v[d].flags & DF_GENERIC)) {
		error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(decls.v[d].name));
		check_args_loose(0, 1);
		in_unsafe = 0;
		return set_type(n, T_BAD_ID);
	}
	if (decls.v[d].flags & DF_GENERIC) {
		u32 d2 = infer_call(n, d, exp);
		if (d2 == NONE) { check_args_loose(0, 1); in_unsafe = 0; return set_type(n, T_BAD_ID); }
		d = d2;
	}
	if (sigs.v[decls.v[d].aux].is_inline && fsig && sigs.v[fsig_id].is_inline) { vpush(inline_edges, sigs.v[fsig_id].decl); vpush(inline_edges, d); vpush(inline_edges, NT(n)); }
	Sig *s = &sigs.v[decls.v[d].aux];
	const char *fname = str_of(decls.v[d].name);
	if (s->is_extern && !marked) error_at(NT(n), "%s is extern, write #unsafe %s(...)", fname, fname);
	if (s->is_unsafe && !marked) error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", fname, fname);
	if (s->is_inline) node_cfl[n] |= C_INLINE;
	int from_for = for_node_cur != NONE;
	if (s->is_inline && !from_for) {
		TypeId last = s->np ? sparams.v[s->pstart + s->np - 1].type : NONE;
		(void)last;
	}
	node_ref[n] = d;
	u32 fb = for_block_body; u32 fnode = for_node_cur;
	for_node_cur = NONE;
	/* not node_aux[n] = check_args(...): checking a block can add nodes and move node_aux */
	args_no_block = 0;
	u32 args_rec = check_args(n, decls.v[d].aux, fname, from_for && s->is_inline);
	node_aux[n] = args_rec;
	for_block_body = fb; (void)fnode;
	TypeId rt = sigs.v[decls.v[d].aux].ret;
	if (args_no_block) { args_no_block = 0; return set_type(n, T_BAD_ID); }   /* nothing further about its value */
	if (types.v[rt].kind == TY_NEVER) reach = 0;
	return set_type(n, rt);
}

static TypeId finish_user_call(u32 n, u32 d, TypeId exp) {
	int before = n_errors;
	StrId name = decls.v[d].name;
	int local = decls.v[d].mod == cur_mod && NK(n) == N_CALL && NK(NA(n)) == N_IDENT;
	TypeId t = finish_user_call_in(n, d, exp);
	if (local && n_errors > before) {
		u32 prelude[] = {prelude_array_mod, prelude_map_mod, prelude_mod, prelude_string_mod, prelude_core_mod};
		if (extra.v[NB(n)] > 0) {   /* the first argument's type names the module to try first: map::get for a Map */
			TypeId t = node_type[extra.v[NB(n) + 1]];
			if (t != NONE && types.v[t].kind == TY_PTR) t = types.v[t].a;
			u32 tm = t != NONE && types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
			for (u32 i = 1; i < 4; i++) if (prelude[i] == tm) { prelude[i] = prelude[0]; prelude[0] = tm; }
		}
		for (u32 i = 0; i < 5; i++) {
			int p = module_lookup(prelude[i], name);
			if (p >= 0 && decls.v[p].kind == D_FN) {
				note_at(NT(n), "%s here is this module's function; to call the prelude function, write %s::%s(...)", str_of(name), mod_shown(prelude[i]), str_of(name));
				break;
			}
		}
	}
	return t;
}

/* the builtins whose declaration carries a real signature, and whose calls are checked against it */
static int bi_has_sig(int b) { return b == BI_PTR || b == BI_WEB_RUN || b == BI_FROM_PTR || b == BI_AS_BYTES || b == BI_AS_BYTES_MUT || b == BI_SIZE || (b >= BI_POOL_MAKE && b <= BI_POOL_FREE) || (b >= BI_THREAD_JOIN && b <= BI_CHAN_EACH); }

static void check_stack_escape(u32 val, TypeId t, u32 place, u32 tok);
static void check_launder(u32 n, TypeId t, u32 tok);
/* does a value of t own buffers a channel copies (a Str, String, Array, Map or Pool inside)? pointers are kept */
static int holds_buffers(TypeId t) {
	Type *ty = &types.v[t];
	switch (ty->kind) {
	case TY_STR: case TY_STRING: case TY_ARRAY: case TY_MAP: case TY_POOL: return 1;
	case TY_OPT: case TY_FIXED: return holds_buffers(ty->a);
	case TY_STRUCT: case TY_UNION: case TY_ERRSET:
		for (u32 i = 0; i < ty->count; i++) if (holds_buffers(tfields.v[ty->fields + i].type)) return 1;
		return 0;
	}
	return 0;
}
/* what the signatures of std/thread's builtins cannot say. res: the argument nodes in parameter order */
static void thread_rules(int bi, u32 n, u32 res, TypeId rt, u32 bytes_default) {
	if (bi == BI_CHAN_MAKE && types.v[rt].kind == TY_CHANNEL) {
		TypeId mt = types.v[rt].a;
		if (type_is_own(mt)) error_at(NT(n), "%s cannot carry own values: a message is copied", type_str(rt));
		else if (holds_buffers(mt) && extra.v[res + 1] == bytes_default)
			error_at(NT(n), "%s holds memory: give the channel room for what its messages hold, make(cap, bytes = n)", type_str(rt));
	}
	if (bi == BI_CHAN_SEND) {
		/* like a push: the message outlives the function, a pointer to a local cannot go */
		u32 x = extra.v[res + 1];
		TypeId t = node_type[x];
		if (t != NONE) { check_launder(x, t, NT(x)); check_stack_escape(x, t, NONE, NT(x)); }
	}
}

/* A call of a #builtin fn declared with a real signature. It is checked against that signature as a call
   of a generic fn is: the type parameters are bound from the written type arguments, a constructor's type,
   the arguments and the expected type, and the parameters resolved under them; the arguments get the same
   modes, marks and messages as any call's. Nothing is instantiated: the Sig exists for this call only.
   Then the call goes to gen as a builtin, its arguments in parameter order. */
static TypeId finish_builtin_sig_call(u32 n, u32 d, TypeId exp) {
	int bi = (int)decls.v[d].aux2;
	int marked = in_unsafe;
	in_unsafe = 0;
	const char *fname = str_of(decls.v[d].name);
	u32 node = decls.v[d].node, rec = NA(node);
	u32 ps = extra.v[rec], np = extra.v[rec + 1];
	TypeId bound[16]; u32 ntp = 0;
	if (decls.v[d].flags & DF_GENERIC) {
		if (!infer_bound(n, d, exp, bound, &ntp)) { check_args_loose(0, 1); return set_type(n, T_BAD_ID); }
	} else if (NF(n) & F_TARGS) {
		error_at(NT(n), "%s is not generic, it takes no type arguments", fname);
		check_args_loose(0, 1);
		return set_type(n, T_BAD_ID);
	}
	u32 sp0 = sparams.n, sg0 = sigs.n;
	TEnv save = tenv; u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	if (ntp) tenv_set(decl_tparams(d, NULL), bound); else tenv.n = 0;
	Sig s = {0};
	s.pstart = sparams.n; s.np = np; s.node = node; s.decl = d; s.local_first = s.local_end = NONE; s.link = NONE;
	s.is_unsafe = (NF(node) & F_UNSAFEFN) != 0;
	for (u32 i = 0; i < np; i++) {
		u32 p = extra.v[ps + i];
		SigParam sp = {TOKSTR(NT(p)), resolve_type(NA(p)), (NF(p) & F_OWN) ? 1 : 0, NB(p), NT(p), NONE};
		vpush(sparams, sp);
	}
	u32 ret = extra.v[rec + 2];
	s.ret = ret == NONE ? T_NOTHING_ID : resolve_type(ret);
	tenv = save; cur_mod = save_mod;
	vpush(sigs, s);
	u32 sig_id = sigs.n - 1;
	if (s.is_unsafe && !marked) error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", fname, fname);
	u32 fb = for_block_body; for_node_cur = NONE;
	u32 res = check_args(n, sig_id, fname, 0);
	for_block_body = fb;
	TypeId rt = sigs.v[sig_id].ret;
	/* a builtin has no Sig of its own, so nothing checked its defaults: a default argument stands for itself in res */
	for (u32 j = 0; j < np; j++) {
		SigParam *sp = &sparams.v[s.pstart + j];
		if (sp->def != NONE && extra.v[res + j] == sp->def) {
			u32 save = cur_mod; cur_mod = decls.v[d].mod;
			check_value(sp->def, sp->type, MV_BORROW);
			cur_mod = save;
		}
	}
	u32 second_def = np > 1 ? sparams.v[s.pstart + 1].def : NONE;
	sparams.n = sp0; sigs.n = sg0;
	/* a missing argument is NONE in res, and was reported: no record then, and none of the rules below,
	   as everything that walks a builtin's arguments expects each one there */
	int have_all = 1;
	for (u32 j = 0; j < np; j++) if (extra.v[res + j] == NONE) have_all = 0;
	/* gen reads the arguments as a builtin call's: a count, then one node per parameter */
	if (have_all) {
		u32 arec = extra.n;
		vpush(extra, np);
		for (u32 j = 0; j < np; j++) vpush(extra, extra.v[res + j]);
		node_aux[n] = arec;
	}
	node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)bi;
	if (have_all && bi >= BI_THREAD_JOIN && bi <= BI_CHAN_EACH) thread_rules(bi, n, res, rt, second_def);
	if (have_all && bi == BI_POOL_INSERT && np == 2) {
		u32 pa = extra.v[res], va = extra.v[res + 1];
		TypeId vt = node_type[va];
		int e1 = n_errors;
		while (NK(pa) == N_MARK) pa = NA(pa);
		check_escape(va, vt, NK(pa) == N_ADDR ? place_root_depth(NA(pa)) : 0, NT(va));
		if (n_errors == e1) check_fresh_push(extra.v[res], va, vt);
	}
	if (have_all && bi == BI_POOL_CLEAR && np == 1 && types.v[rt].kind == TY_NOTHING) {
		TypeId pt = node_type[extra.v[res]];
		if (types.v[pt].kind == TY_PTR) pt = types.v[pt].a;
		if (types.v[pt].kind == TY_POOL && type_is_own(types.v[pt].a)) error_at(NT(n), "no clear for %s: elements are own, use pool::free", type_str(pt));
	}
	if (types.v[rt].kind == TY_NEVER) reach = 0;
	return set_type(n, rt);
}

/* the builtins that exist only as for-loop sources, called as a loop's iterator */
static int bi_loop_only(int b) { return b == BI_POOL_EACH || b == BI_POOL_EACH_MUT || b == BI_POOL_FREE || b == BI_CHAN_EACH; }

/* a call of the builtin that declaration d stands for, from a dot-call or a qualified name */
static TypeId call_builtin_decl(u32 n, u32 d, TypeId exp, int mark, int via_dot) {
	int b = (int)decls.v[d].aux2;
	if (bi_loop_only(b)) {
		error_at(NT(n), "%s hands out each element: write for x in %s(...) { ... }", str_of(decls.v[d].name), str_of(decls.v[d].name));
		check_args_loose(0, 1);
		return set_type(n, T_BAD_ID);
	}
	in_unsafe = mark;
	if (bi_has_sig(b)) return finish_builtin_sig_call(n, d, exp);
	node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b;
	(void)via_dot;
	return check_builtin(n, b, exp);
}

/* the return type of declaration d, with its type parameters (if any) as placeholders */
static TypeId fn_ret_pattern(u32 d, TypeId *ph, u32 *ntp) {
	if (!(decls.v[d].flags & DF_GENERIC)) {
		*ntp = 0;
		if (decls.v[d].flags & DF_BUILTIN) {   /* has no Sig: read its result type off the declaration */
			u32 ret = extra.v[NA(decls.v[d].node) + 2], save_mod = cur_mod;
			cur_mod = decls.v[d].mod;
			TypeId r = ret != NONE ? resolve_type(ret) : T_NOTHING_ID;
			cur_mod = save_mod;
			return r;
		}
		return sigs.v[decls.v[d].aux].ret;
	}
	u32 ret = extra.v[NA(decls.v[d].node) + 2];
	*ntp = placeholders(d, ph);
	TEnv save = tenv; u32 save_mod = cur_mod;
	cur_mod = decls.v[d].mod;
	tenv_set(decl_tparams(d, NULL), ph);
	int q = errors_quiet, dc = diag_collect, ne = n_errors;   /* a pattern: the instance reports a bad type */
	errors_quiet = 1; diag_collect = 0;
	TypeId r = ret != NONE ? resolve_type(ret) : T_NOTHING_ID;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	tenv = save; cur_mod = save_mod;
	return r;
}

/* T, or what a constructor wraps T in: ?T and T or E */
static TypeId ctor_base(TypeId r) {
	Type *t = &types.v[r];
	return t->kind == TY_OPT || t->kind == TY_RESULT ? t->a : r;
}
static int is_type_of_decl(TypeId t, u32 d) {
	Type *ty = &types.v[t];
	return (ty->kind == TY_STRUCT || ty->kind == TY_UNION || ty->kind == TY_STR || ty->kind == TY_STRING || ty->kind == TY_ARRAY || ty->kind == TY_SLICE || ty->kind == TY_MAP || ty->kind == TY_POOL || ty->kind == TY_HANDLE || ty->kind == TY_THREAD || ty->kind == TY_CHANNEL) && !(ty->flags & TF_VARIANT) && ty->decl == d;
}

/* Type.fn(args): fn is declared next to the type and returns it, or ?T, or T or E.
   The type arguments written before the dot bind those of the function's result. */
static TypeId check_type_call(u32 n, TypeId exp, int mark) {
	u32 recv = NA(n), tyname = NA(recv);
	StrId fname = TOKSTR(NT(n));
	u32 rec = NB(tyname), nn = extra.v[rec];
	StrId first = extra.v[rec + 1];
	u32 nargs = extra.v[rec + 1 + nn];
	gather_args(n, NONE);
	u32 mod = cur_mod;
	if (NA(tyname) != NONE) {
		mod = lookup_import(cur_mod, NA(tyname), NT(tyname));
		if (mod == NONE) { check_args_loose(0, 0); return set_type(n, T_BAD_ID); }
	} else for (u32 k = 0; k < tenv.n; k++) if (tenv.names[k] == first) {
		error_at(NT(tyname), "%s is a type parameter, it has no constructor functions", str_of(first));
		check_args_loose(0, 0); return set_type(n, T_BAD_ID);
	}
	int td = module_lookup(mod, first);
	/* Str, Array and Map are in every module: their declarations are in the prelude */
	if (td < 0 && first == S_Str && NA(tyname) == NONE && prelude_mod != NONE) { td = module_lookup(prelude_mod, S_Str); mod = prelude_mod; }
	if (td < 0 && first == S_Array && NA(tyname) == NONE && array_decl != NONE) { td = (int)array_decl; mod = prelude_array_mod; }
	if (td < 0 && first == S_Map && NA(tyname) == NONE && map_decl != NONE) { td = (int)map_decl; mod = prelude_map_mod; }
	if (td < 0 && first == S_String && NA(tyname) == NONE && string_decl != NONE) { td = (int)string_decl; mod = prelude_string_mod; }
	if (td < 0 || decls.v[td].kind != D_TYPE) {
		if (NA(tyname) == NONE && is_builtin_type_name(first)) error_at(NT(tyname), "%s has no constructor functions", str_of(first));
		else error_at(NT(tyname), "unknown type %s%s", str_of(first), did_you_mean(first, NEAR_TYPE, mod));
		check_args_loose(0, 0); return set_type(n, T_BAD_ID);
	}
	if (nn > 1) { error_at(NT(tyname), "%s is a variant, it has no constructor functions", str_of(first)); check_args_loose(0, 0); return set_type(n, T_BAD_ID); }
	if (mod != cur_mod) visible((u32)td, NT(tyname));
	u32 tmod = decls.v[td].mod;
	int fd = module_lookup(tmod, fname);
	if (fd < 0 || decls.v[fd].kind != D_FN) {
		error_at(NT(n), "%s has no function %s in %s%s", str_of(first), str_of(fname), mods.v[tmod].name == NONE ? "its module" : mod_shown(tmod), did_you_mean(fname, NEAR_CTOR, tmod));
		check_args_loose(0, 0); return set_type(n, T_BAD_ID);
	}
	if (!visible((u32)fd, NT(n))) { check_args_loose(0, 0); return set_type(n, T_BAD_ID); }
	TypeId ph[16]; u32 ntp;
	TypeId pat = fn_ret_pattern((u32)fd, ph, &ntp);
	TypeId base = ctor_base(pat);
	if (!is_type_of_decl(base, (u32)td)) {
		char c = str_of(first)[0]; if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
		error_at(NT(n), "%s.%s is not a constructor of %s: it returns %s; call it as %c.%s()", str_of(first), str_of(fname), str_of(first), type_str(pat), c, str_of(fname));
		check_args_loose(0, 0); return set_type(n, T_BAD_ID);
	}
	/* the type as written: Pool(Ship) is concrete, a bare Pool is left to inference */
	TypeId written = NONE;
	if (!(decls.v[td].flags & DF_GENERIC)) written = decls.v[td].type;
	else if (nargs) { written = resolve_type_name(tyname, 1); if (types.v[written].kind == TY_BAD) { check_args_loose(0, 0); return set_type(n, T_BAD_ID); } }
	set_type(recv, written != NONE ? written : T_BAD_ID);
	if (decls.v[fd].flags & DF_BUILTIN) {
		/* Array(T).with_cap(n) and friends: the compiler's own constructor, the type as written is the result */
		int bi = (int)decls.v[fd].aux2;
		if (bi != BI_WITH_CAP && bi != BI_WITH_LEN && bi != BI_FROM_PTR && bi != BI_POOL_MAKE && bi != BI_CHAN_MAKE) {
			error_at(NT(n), "%s is not a constructor, call it on a value: x.%s(...)", str_of(fname), str_of(fname));
			check_args_loose(0, 0); return set_type(n, T_BAD_ID);
		}
		if (bi == BI_WITH_CAP || bi == BI_WITH_LEN) {
			if (written == NONE) {
				error_at(NT(n), "%s.%s needs its type arguments: %s(...).%s(n)", str_of(first), str_of(fname), str_of(first), str_of(fname));
				check_args_loose(0, 0); return set_type(n, T_BAD_ID);
			}
			ctor_written = written;
			node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)bi; in_unsafe = mark;
			return check_builtin(n, bi, exp);
		}
		/* from_ptr, Pool's make and Channel's make carry real signatures: checked like a generic fn's, below */
	}
	if (written != NONE && (decls.v[fd].flags & DF_GENERIC)) {
		TypeId seed[16]; for (u32 i = 0; i < 16; i++) seed[i] = NONE;
		unify(base, written, seed);
		memcpy(ctor_seed, seed, sizeof seed); ctor_seeded = 1;
	}
	in_unsafe = mark;
	TypeId rt = (decls.v[fd].flags & DF_BUILTIN) ? finish_builtin_sig_call(n, (u32)fd, exp) : finish_user_call(n, (u32)fd, exp);
	ctor_seeded = 0;
	if (written != NONE && types.v[rt].kind != TY_BAD && ctor_base(rt) != written)
		error_at(NT(n), "%s.%s returns %s, not %s", str_of(first), str_of(fname), type_str(rt), type_str(written));
	return rt;
}

/* a #builtin fn is reached as Type.name(...) or x.name(...), never by its own name */
static void builtin_fn_misuse(u32 n, u32 d) {
	StrId name = decls.v[d].name;
	int bi = (int)decls.v[d].aux2;
	if (bi == BI_SLICE) error_at(NT(n), "slice is called on a value: x.slice(i, j)");
	else if (bi == BI_WITH_CAP || bi == BI_WITH_LEN) error_at(NT(n), "%s is a constructor: write Type.%s(n), as in Array(T).%s(n)", str_of(name), str_of(name), str_of(name));
	else error_at(NT(n), "%s is a #builtin fn: call it on a value, x.%s(...), or through its module, module::%s(...)", str_of(name), str_of(name), str_of(name));
	check_args_loose(0, 0);
}
/* a #builtin fn named through its module, module::f(...): constructors and slice are called the other way */
static int builtin_by_module_ok(u32 d) {
	int bi = (int)decls.v[d].aux2;
	return bi != BI_WITH_CAP && bi != BI_WITH_LEN && bi != BI_SLICE;
}
/* can x.slice(a, b) take a receiver of this type without a prelude function: a [N]T or a pointer to one */
static int fixed_slice_recv(TypeId t) {
	if (types.v[t].kind == TY_PTR) t = types.v[t].a;
	return types.v[t].kind == TY_FIXED;
}

/* f(args) where f is a value of type *fn: the arguments are positional, each checked against its
   parameter as for a call of a function with that signature */
/* argument a for the parameter f of a *fn type, checked as for a call of a function with that parameter:
   &mut and mut marks, own (f.offset) included */
static void check_fnptr_arg(u32 a, TField f) {
	TypeId pt = f.type;
	if (types.v[pt].kind == TY_PTR) { check_ptr_arg(a, pt, "the function"); return; }
	if (NK(a) == N_MARK && NX(a) == MARK_MUT) { error_at(NT(a), "nothing to mutate"); check_expr(NA(a), NONE); return; }
	if (NK(a) == N_ADDR) { error_at(NT(a), "the function takes %s by value, write %s", type_str(pt), arg_text(a)); check_expr(NA(a), NONE); set_type(a, T_BAD_ID); return; }
	int marked = NK(a) == N_MARK && NX(a) == MARK_OWN;
	if (f.offset && !marked && type_is_own(pt) && !is_place(a))
		error_at(NT(a), "the function takes this argument by own, write own %s", NK(a) == N_IDENT ? str_of(NA(a)) : "...");
	TypeId vt = check_value(a, pt, type_is_own(pt) ? MV_MOVE : MV_BORROW);
	if (f.offset && marked && (node_cfl[NA(a)] & C_RO) && (types.v[vt].flags & TF_HAS_MUT) && is_place(NA(a)))
		error_at(NT(a), "read-only value cannot be passed by own: %s holds a *mut the function could write through", type_str(vt));
}

static TypeId check_fnptr_call(u32 n, u32 callee, TypeId exp) {
	/* the callee may be a call itself and gather its own arguments: keep ours first */
	u32 na = call_nargs, args_small[64], *args = na <= 64 ? args_small : xrealloc(NULL, na * sizeof *args);
	memcpy(args, call_args, na * sizeof *args);
	TypeId ft = check_expr(callee, NONE);
	if (types.v[ft].kind != TY_FNPTR) {
		if (types.v[ft].kind != TY_BAD) error_at(NT(n), "%s cannot be called", type_str(ft));
		for (u32 i = 0; i < na; i++) check_expr(NK(args[i]) == N_NAMED ? NA(args[i]) : args[i], NONE);
		if (args != args_small) free(args);
		return set_type(n, T_BAD_ID);
	}
	Type *t = &types.v[ft];
	u32 np = t->count;
	if (NF(n) & F_TARGS) error_at(NT(n), "a call through a pointer takes no type arguments");
	u32 res[64];
	for (u32 i = 0; i < np && i < 64; i++) res[i] = i < na ? args[i] : NONE;
	if (na != np) error_at(NT(n), "the function takes %u argument%s, not %u", np, np == 1 ? "" : "s", na);
	for (u32 i = np; i < na; i++) check_expr(NK(args[i]) == N_NAMED ? NA(args[i]) : args[i], NONE);
	if (args != args_small) free(args);
	for (u32 i = 0; i < np && i < 64; i++) {
		u32 a = res[i];
		if (a == NONE) continue;
		if (NK(a) == N_NAMED) { error_at(NT(a), "a call through a pointer takes positional arguments only"); check_expr(NA(a), NONE); continue; }
		check_fnptr_arg(a, tfields.v[t->fields + i]);
	}
	u32 rec = extra.n;
	for (u32 i = 0; i < np && i < 64; i++) vpush(extra, res[i]);
	node_aux[n] = rec;
	node_ref[n] = NONE;
	node_cfl[n] |= C_FNCALL;
	return set_type(n, t->b);
}

/* is d a binding or static whose type is *fn, so a call of its name goes through the pointer */
static int fnptr_decl(int d) {
	if (d < 0) return 0;
	Decl *dd = &decls.v[d];
	if (dd->kind == D_LOCAL || dd->kind == D_PARAM) return types.v[dd->type].kind == TY_FNPTR;
	if (dd->kind == D_STATIC) return types.v[static_type((u32)d)].kind == TY_FNPTR;
	return 0;
}

/* a bare call of what a use brings in: as if written qualified */
static COLD TypeId call_used(u32 n, u32 callee, u32 d, TypeId exp, int mark) {
	if (decls.v[d].kind == D_STATIC && fnptr_decl((int)d)) return check_fnptr_call(n, callee, exp);
	if (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN) {
		error_at(NT(callee), "%s is not a function", str_of(decls.v[d].name));
		check_args_loose(0, 0);
		return set_type(n, T_BAD_ID);
	}
	node_ref[callee] = d;
	if (decls.v[d].flags & DF_BUILTIN) {
		if (!builtin_by_module_ok(d)) { builtin_fn_misuse(n, d); return set_type(n, T_BAD_ID); }
		return call_builtin_decl(n, d, exp, mark, 0);
	}
	in_unsafe = mark;
	return finish_user_call(n, d, exp);
}

/* x.f(...) where x is ?T or T or E and f exists for T: the receiver is to be unwrapped first. 1 when reported. */
static COLD int dot_call_on_wrapped(u32 n, StrId name, TypeId rt) {
	TypeId t = types.v[rt].kind == TY_PTR ? types.v[rt].a : rt;
	if (types.v[t].kind != TY_OPT && types.v[t].kind != TY_RESULT) return 0;
	TypeId inner = types.v[t].a;
	u32 d = lookup_fn_for_dot(name, inner);
	if (d == NONE) {
		/* a pointer parameter takes the payload's address */
		d = lookup_fn_for_dot(name, type_ptr(inner, 0));
		if (d == NONE) return 0;
	}
	/* a #builtin has no Sig */
	u32 sid = decls.v[d].aux;
	TypeId p0 = sid != NONE && sigs.v[sid].np ? sparams.v[sigs.v[sid].pstart].type : NONE;
	error_at(NT(n), "%s takes %s, but %s is %s: unwrap it first, (x orelse ...).%s()", str_of(name), p0 != NONE ? type_str(p0) : type_str(inner),
		arg_text(call_args[0]), type_str(t), str_of(name));
	check_args_loose(1, 0);
	return 1;
}

/* text to a number, as other languages spell it: the parse_ function to write instead */
static COLD const char *parse_habit(const char *nm) {
	static const char *ints[] = {"to_int", "to_i", "to_integer", "as_int", "parse", "atoi", "parseInt", "toInt", "stoi", "int_parse", "to_i64"};
	static const char *floats[] = {"to_float", "to_f", "to_double", "to_f64", "atof", "parseFloat", "toFloat", "toDouble", "stof", "stod"};
	for (u32 i = 0; i < sizeof ints / sizeof *ints; i++) if (!strcmp(nm, ints[i])) return "parse_int";
	for (u32 i = 0; i < sizeof floats / sizeof *floats; i++) if (!strcmp(nm, floats[i])) return "parse_float";
	return NULL;
}

/* x.f(...) found nothing: the nearest name, or for an op_ function the signature the caller needs */
static COLD void dot_call_missing(u32 n, StrId name, TypeId rt) {
	TypeId t = types.v[rt].kind == TY_PTR ? types.v[rt].a : rt;
	const char *nm = str_of(name);
	if (types.v[t].kind == TY_BAD) return;   /* the receiver failed already */
	int k = types.v[t].kind;
	if (k == TY_ARRAY || k == TY_SLICE || k == TY_FIXED) {
		static const char *alt[][2] = {{"find", "index_where"}, {"any", "contains_where"}, {"count", "count_where"}, {"sort_by_key", "sort_by"}, {"extend_from_slice", "extend"}, {"append", "extend"}, {"position", "index_where"}, {"index_of", "index"}};
		static const char *loop[] = {"map", "filter", "reduce", "fold", "first", "reversed", "all", "for_each", "each"};
		for (u32 i = 0; i < 8; i++) if (!strcmp(nm, alt[i][0])) { error_at(NT(n), "no %s on %s: write xs.%s(...)", nm, type_str(t), alt[i][1]); return; }
		for (u32 i = 0; i < 9; i++) if (!strcmp(nm, loop[i])) { error_at(NT(n), "there is no %s on %s: write a for loop", nm, type_str(t)); return; }
	}
	if (!strcmp(nm, "to_string") && type_is_num(t)) { error_at(NT(n), "number to text: write fmt(value)"); return; }
	if (k == TY_STR || k == TY_STRING) {
		const char *to = parse_habit(nm);
		if (to) { error_at(NT(n), "no %s on %s: write s.%s(), which gives %s", nm, type_str(t), to, to[6] == 'i' ? "?int" : "?f64"); return; }
	}
	if (!strcmp(nm, "unwrap") && (types.v[t].kind == TY_OPT || types.v[t].kind == TY_RESULT)) { error_at(NT(n), "there is no unwrap: write value orelse panic(\"...\")"); return; }
	if (!strcmp(nm, "value_or") && (types.v[t].kind == TY_OPT || types.v[t].kind == TY_RESULT)) { error_at(NT(n), "there is no value_or: write value orelse default_value"); return; }
	if (!strncmp(nm, "op_", 3) && types.v[t].kind == TY_STRUCT && inst_ctx != NONE) {
		/* the caller is a generic function of another module: say what the type lacks */
		char sig[512]; size_t l = 0;
		sig[0] = 0;
		u32 site_mod = err_site != NONE ? toks.v[err_site].mod : cur_mod;
		for (u32 i = 1; i < call_nargs && l < 400; i++) {
			TypeId at = peek_arg_w(call_args[i], 0);
			TypeId bare = types.v[at].kind == TY_PTR ? types.v[at].a : at;
			u32 dm = types.v[bare].decl != NONE ? decls.v[types.v[bare].decl].mod : site_mod;
			const char *q = dm != site_mod && mods.v[dm].name != NONE ? str_of(mods.v[dm].name) : "";
			/* the parameter is named after the argument when that is a plain name */
			u32 a = call_args[i];
			while (NK(a) == N_MARK || NK(a) == N_ADDR) a = NA(a);
			char pn[2] = {(char)('a' + (int)i - 1), 0};
			const char *pname = NK(a) == N_IDENT ? str_of(NA(a)) : pn;
			l += (size_t)snprintf(sig + l, sizeof sig - l, ", %s: %s%s%s%s", pname, types.v[at].kind == TY_PTR ? (types.v[at].b ? "*mut " : "*") : "",
				q, *q ? "::" : "", type_str(bare));
		}
		/* the receiver's form: its mark, or its pointer type */
		u32 r = call_nargs ? call_args[0] : NONE;
		int pm = types.v[rt].kind == TY_PTR ? types.v[rt].b != 0 : r != NONE && ((NK(r) == N_ADDR && (NF(r) & F_MUT)) || (NK(r) == N_MARK && NX(r) == MARK_MUT));
		int pr = !pm && (types.v[rt].kind == TY_PTR || (r != NONE && NK(r) == N_ADDR));
		error_at(NT(n), "%s has no %s: write fn %s(%s: %s%s%s) in %s's module", type_str(t), nm, nm, pm ? "out" : "x", pm ? "*mut " : pr ? "*" : "", type_str(t), sig, type_str(t));
		return;
	}
	const char *hint = module_function_hint(name, t);
	error_at(NT(n), "no %s for %s in this module or %s's module%s", nm, type_str(rt), type_str(rt), *hint ? hint : near_dot(name, rt));
}

/* JSON defaults are ordinary checked functions. Only calls that need a default
   create one, cached per concrete type and direction; no runtime type metadata. */
typedef struct { TypeId type; u32 decl; int decode; } JsonDefault;
static VEC(JsonDefault) json_defaults;
static u32 json_mod = NONE;

static u32 json_module(void) {
	if (json_mod != NONE) return json_mod;
	for (u32 m = 0; m < mods.n; m++)
		if (mods.v[m].is_std && mods.v[m].std_name == intern_c("json")) { json_mod = mods.v[m].unit; break; }
	return json_mod;
}

static u32 json_ident(u32 tok, const char *name) {
	return mk_node(N_IDENT, 0, 0, synth_tok(tok, name), intern_c(name), 0);
}
static u32 json_type(u32 tok, TypeId t) { return mk_node(N_TY_RESOLVED, 0, 0, tok, t, 0); }
static u32 json_block(u32 tok, const u32 *stmts, u32 n) {
	u32 rec = extra.n;
	for (u32 i = 0; i < n; i++) vpush(extra, stmts[i]);
	return mk_node(N_BLOCK, 0, 0, tok, rec, n);
}
static u32 json_call(u32 tok, const char *name, const u32 *args, u32 n, TypeId targ) {
	u32 callee = json_ident(tok, name), tn = targ == NONE ? NONE : json_type(tok, targ);
	u32 rec = extra.n;
	vpush(extra, n);
	for (u32 i = 0; i < n; i++) vpush(extra, args[i]);
	if (tn != NONE) { vpush(extra, 1); vpush(extra, tn); }
	u32 call = mk_node(N_CALL, tn == NONE ? 0 : F_TARGS, 0, tok, callee, rec);
	int d = module_lookup(json_mod, intern_c(name));
	if (d < 0 && !strcmp(name, "err")) d = module_lookup(prelude_core_mod, intern_c(name));
	if (d >= 0) { node_ref[call] = (u32)d; node_cfl[call] |= C_DIRECT; }
	return call;
}
/* expr orelse e { return err(e) } */
static u32 json_try(u32 tok, u32 expr) {
	u32 e = json_ident(tok, "e"), args[] = {e};
	u32 err = json_call(tok, "err", args, 1, NONE);
	u32 ret = mk_node(N_RETURN, 0, 0, tok, err, 0);
	u32 block = json_block(tok, &ret, 1), rec = extra.n;
	vpush(extra, ORELSE_BLOCK); vpush(extra, NT(e)); vpush(extra, block);
	return mk_node(N_ORELSE, 0, 0, tok, expr, rec);
}
static u32 json_mut_writer(u32 tok) {
	return mk_node(N_MARK, 0, MARK_MUT, tok, json_ident(tok, "w"), 0);
}

/* Validate a field through the standard container adapters. Struct fields are
   checked when their own default is requested, so recursive structs terminate.
   A user hook defines its own representation and is checked normally instead. */
static int json_field_ok(TypeId t, int decode) {
	Type ty = types.v[t];
	if (ty.kind == TY_PTR || type_is_own(t)) return 0;
	if (ty.decl != NONE) {
		u32 mod = decls.v[ty.decl].mod;
		int d = module_lookup(mod, op_key(decode ? S_op_from_json : S_op_to_json, type_nominal(t)));
		if (d >= 0 && (decls.v[d].flags & DF_PUB)) return 1;
	}
	if (type_is_num(t) || ty.kind == TY_BOOL || ty.kind == TY_STR || ty.kind == TY_STRING) return 1;
	switch (ty.kind) {
	case TY_STRUCT: return !(ty.flags & (TF_ERROR | TF_VARIANT));
	case TY_OPT: case TY_ARRAY: return json_field_ok(ty.a, decode);
	case TY_FIXED: case TY_SLICE: return !decode && json_field_ok(ty.a, decode);
	case TY_MAP: return ty.a == T_STR_ID && json_field_ok(ty.b, decode);
	default: return 0;
	}
}

static u32 json_default(TypeId t, int decode, u32 tok) {
	if (types.v[t].kind != TY_STRUCT || (types.v[t].flags & (TF_OWN | TF_ERROR | TF_VARIANT)) || json_module() == NONE) return NONE;
	for (u32 i = 0; i < json_defaults.n; i++)
		if (json_defaults.v[i].type == t && json_defaults.v[i].decode == decode) return json_defaults.v[i].decl;
	for (u32 i = 0; i < types.v[t].count; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		if (!json_field_ok(f.type, decode)) {
			error_at(tok, "cannot automatically %s %s.%s: %s has no JSON conversion; define %s for %s", decode ? "decode" : "encode", type_str(t), str_of(f.name), type_str(f.type), decode ? "op_from_json" : "op_to_json", type_str(t));
			return NONE;
		}
	}
	int vd = module_lookup(json_mod, intern_c(decode ? "Value" : "Writer"));
	int ed = module_lookup(json_mod, intern_c("Mismatch"));
	if (vd < 0 || ed < 0) return NONE;
	TypeId param = type_ptr(decls.v[vd].type, !decode);
	TypeId ret = decode ? type_result(t, decls.v[ed].type) : T_NOTHING_ID;
	u32 first = nodes.n, nf = types.v[t].count;
	VecU32 stmts = {0}, fields = {0};
	if (decode) {
		u32 args[] = {json_ident(tok, "v")};
		u32 check = json_try(tok, json_call(tok, "expect_object", args, 1, NONE));
		vpush(stmts, mk_node(N_EXPRSTMT, 0, 0, tok, check, 0));
	}
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		u32 ft = synth_tok(f.tok, str_of(f.name));
		u32 key = mk_node(N_STR, 0, 0, ft, f.name, 0);
		if (decode) {
			u32 args[] = {json_ident(ft, "v"), key};
			u32 value = json_try(ft, json_call(ft, "read", args, 2, f.type));
			vpush(fields, mk_node(N_NAMED, 0, 0, ft, value, 0));
		} else {
			u32 value = mk_node(N_FIELDX, 0, 0, ft, json_ident(ft, "x"), 0);
			u32 args[] = {json_mut_writer(ft), key, value};
			u32 call = json_call(ft, "field", args, 3, NONE);
			vpush(fields, mk_node(N_EXPRSTMT, 0, 0, ft, call, 0));
		}
	}
	if (decode) {
		u32 ty = mk_node(N_TYPEREF, 0, 0, tok, json_type(tok, t), 0), rec = extra.n;
		vpush(extra, nf); for (u32 i = 0; i < nf; i++) vpush(extra, fields.v[i]);
		u32 value = mk_node(N_CALL, 0, 0, tok, ty, rec);
		vpush(stmts, mk_node(N_RETURN, 0, 0, tok, value, 0));
	} else {
		u32 body = json_block(tok, fields.v, fields.n), rec = extra.n;
		vpush(extra, 0); vpush(extra, body);
		u32 block = mk_node(N_BLOCKEXPR, 0, 0, tok, rec, 0);
		u32 args[] = {json_mut_writer(tok), block};
		u32 call = json_call(tok, "object", args, 2, NONE);
		vpush(stmts, mk_node(N_EXPRSTMT, 0, 0, tok, call, 0));
	}
	u32 body = json_block(tok, stmts.v, stmts.n);
	free(stmts.v); free(fields.v);
	u32 p0 = mk_node(N_PARAM, 0, 0, synth_tok(tok, decode ? "v" : "x"), json_type(tok, decode ? param : t), NONE);
	u32 p1 = decode ? NONE : mk_node(N_PARAM, 0, 0, synth_tok(tok, "w"), json_type(tok, param), NONE);
	u32 rt = json_type(tok, ret), ps = extra.n;
	vpush(extra, p0); if (!decode) vpush(extra, p1);
	u32 rec = extra.n;
	vpush(extra, ps); vpush(extra, decode ? 1 : 2); vpush(extra, rt); vpush(extra, body);
	StrId name = decode ? S_op_from_json : S_op_to_json;
	u32 node = mk_node(N_FN, 0, 0, synth_tok(tok, str_of(name)), rec, 0);
	u32 mod = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : cur_mod;
	u32 d = new_decl(D_FN, mod, name, node, err_site != NONE ? err_site : tok);
	decls.v[d].flags = DF_INSTANCE;
	node_ref[node] = d;
	sig_from(d, ps, decode ? 1 : 2, rt, 0);
	JsonDefault entry = {t, d, decode}; vpush(json_defaults, entry);
	push_span(d, first, nodes.n);
	vpush(pending_insts, d);
	return d;
}

/* op_from_json[T](v): T selects the overload; the hook's own generic parameters
   are inferred from its successful return type (Array(T), Box(T), ?T, ...). */
static TypeId check_json_decoder(u32 n, TypeId exp, u32 mod, int mark) {
	u32 at = NB(n) + 1 + extra.v[NB(n)];
	if (!(NF(n) & F_TARGS) || extra.v[at] != 1) {
		error_at(NT(n), "write op_from_json[T](value): the target type selects the decoder");
		check_args_loose(0, 1);
		return set_type(n, T_BAD_ID);
	}
	TypeId t = resolve_type(extra.v[at + 1]);
	if (t == T_BAD_ID) return set_type(n, t);
	StrId name = intern_c("op_from_json"), key = op_key(name, type_nominal(t));
	u32 tm = types.v[t].decl != NONE ? decls.v[types.v[t].decl].mod : NONE;
	int d = tm != NONE ? module_lookup(tm, key) : -1;
	if (d >= 0 && tm != mod && !(decls.v[d].flags & DF_PUB)) d = -1;
	if (d < 0) d = module_lookup(mod, key);
	if (d < 0) {
		int before = n_errors;
		d = (int)json_default(t, 1, NT(n));
		if (n_errors != before) return set_type(n, T_BAD_ID);
	}
	if (d < 0) {
		error_at(NT(n), "%s has no op_from_json: write fn op_from_json(v: *json::Value) -> %s or json::Mismatch in %s's module", type_str(t), type_str(t), type_str(t));
		check_args_loose(0, 1);
		return set_type(n, T_BAD_ID);
	}
	if (decls.v[d].flags & DF_GENERIC) {
		TypeId ph[16], bound[16]; u32 ntp;
		TypeId pat = fn_ret_pattern((u32)d, ph, &ntp);
		for (u32 i = 0; i < 16; i++) bound[i] = NONE;
		unify(types.v[pat].kind == TY_RESULT ? types.v[pat].a : pat, t, bound);
		if (!all_bound((u32)d, bound, ntp, NT(n), "op_from_json")) return set_type(n, T_BAD_ID);
		d = (int)instantiate_fn((u32)d, bound, ntp, NT(n));
		if (d < 0) return set_type(n, T_BAD_ID);
	}
	Sig sig = sigs.v[decls.v[d].aux];
	TypeId ret = sig.ret;
	u32 jm = json_module();
	int vd = jm != NONE ? module_lookup(jm, intern_c("Value")) : -1;
	int ed = jm != NONE ? module_lookup(jm, intern_c("Mismatch")) : -1;
	if (types.v[ret].kind != TY_RESULT || types.v[ret].a != t || ed < 0 || types.v[ret].b != decls.v[ed].type ||
	    sig.np != 1 || vd < 0 || sparams.v[sig.pstart].type != type_ptr(decls.v[vd].type, 0)) {
		error_at(NT(n), "op_from_json for %s must be op_from_json(v: *json::Value) -> %s or json::Mismatch", type_str(t), type_str(t));
		return set_type(n, T_BAD_ID);
	}
	NF(n) &= ~F_TARGS;   /* the explicit target has already selected and instantiated the hook */
	in_unsafe = mark;
	return finish_user_call(n, (u32)d, exp);
}

static TypeId check_call_in(u32 n, TypeId exp);
static TypeId check_call(u32 n, TypeId exp) {
	if (NK(n) != N_DOTCALL) return check_call_in(n, exp);
	u32 save = dot_recv;
	dot_recv = NA(n);
	TypeId r = check_call_in(n, exp);
	dot_recv = save;
	return r;
}
static TypeId check_call_in(u32 n, TypeId exp) {
	int mark = in_unsafe;   /* handed on to the callee at the end, nested calls must not see it */
	in_unsafe = 0;
	/* Type.f(args) is a constructor call; a call the checker made itself (x.op_fmt() on a variant value) is not */
	if (NK(n) == N_DOTCALL && NK(NA(n)) == N_TYPEREF && !(node_cfl[n] & C_USERIDX)) return check_type_call(n, exp, mark);
	if (NK(n) == N_DOTCALL) {
		StrId name = TOKSTR(NT(n));
		u32 recv = NA(n);
		TypeId rt = recv_type_peek(recv);
		u32 d = lookup_for_call(n, name, rt);
		if (d == NONE && name == S_op_to_json) {
			int before = n_errors;
			d = json_default(rt, 0, NT(n));
			if (n_errors != before) return set_type(n, T_BAD_ID);
		}
		gather_args(n, recv);
		if (d != NONE) {
			in_unsafe = mark;
			if (decls.v[d].flags & DF_BUILTIN) return call_builtin_decl(n, d, exp, mark, 1);
			return finish_user_call(n, d, exp);
		}
		if (dot_call_on_wrapped(n, name, rt)) return set_type(n, T_BAD_ID);
		if (!strcmp(str_of(name), "null")) { error_at(NT(n), "there is no null: write none for an optional"); return set_type(n, T_BAD_ID); }
	for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT) {
			if (b == BI_SLICE && !fixed_slice_recv(rt)) break;   /* slice belongs to Array, Str and String, and a fixed array */
			node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b; in_unsafe = mark; return check_builtin(n, b, exp);
		}
		/* obj.cb(x): a field that holds a *fn is called through it */
		TypeId rt0 = types.v[rt].kind == TY_PTR ? types.v[rt].a : rt;
		if (types.v[rt0].kind == TY_STRUCT) {
			TypeId fty = tfield_type(rt0, name, NULL, NULL);
			if (fty != NONE && types.v[fty].kind == TY_FNPTR) {
				u32 fld = mk_node(N_FIELDX, 0, 0, NT(n), recv, 0);
				NK(n) = N_CALL; NA(n) = fld;
				gather_args(n, NONE);
				return check_fnptr_call(n, fld, exp);
			}
		}
		dot_call_missing(n, name, rt);
		check_args_loose(1, 0);
		return set_type(n, T_BAD_ID);
	}
	u32 callee = NA(n);
	gather_args(n, NONE);
	if (node_cfl[n] & C_DIRECT) {
		u32 d = node_ref[n];
		if (decls.v[d].flags & DF_BUILTIN) return call_builtin_decl(n, d, exp, mark, 0);
		in_unsafe = mark;
		return finish_user_call(n, d, exp);
	}
	if (NX(n) == CALL_ISTR) { node_cfl[n] |= C_BUILTIN; node_ref[n] = BI_FMT; in_unsafe = mark; return check_builtin(n, BI_FMT, exp); }   /* "a ${x}" */
	if (NK(callee) == N_TYPEREF) return check_constructor(n, callee, exp);
	if ((NK(callee) == N_IDENT && NA(callee) == S_op_from_json) ||
	    (NK(callee) == N_QUAL && NB(callee) == S_op_from_json)) {
		u32 m = NK(callee) == N_QUAL ? lookup_import(cur_mod, NA(callee), NT(callee)) : cur_mod;
		if (m == NONE) return set_type(n, T_BAD_ID);
		return check_json_decoder(n, exp, m, mark);
	}
	if (NK(callee) == N_IDENT) {
		StrId name = NA(callee);
		int d = lookup_local(name);
		if (d >= 0 && types.v[decls.v[d].type].kind == TY_BLOCK) {
			/* calling a #block parameter */
			if (NF(n) & F_TARGS) error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(name));
			TypeId bt = decls.v[d].type;
			node_ref[n] = (u32)d; node_cfl[n] |= C_BLOCKCALL; node_ref[callee] = (u32)d;
			if (call_nargs != types.v[bt].count) error_at(NT(n), "%s takes %u arguments", str_of(name), types.v[bt].count);
			u32 rec = extra.n;
			for (u32 i = 0; i < types.v[bt].count; i++) vpush(extra, i < call_nargs ? call_args[i] : NONE);
			u32 *args = xrealloc(NULL, (call_nargs + 1) * 4); memcpy(args, call_args, call_nargs * 4);
			u32 cn = call_nargs;
			for (u32 i = 0; i < types.v[bt].count && i < cn; i++) {
				TField f = tfields.v[types.v[bt].fields + i];
				if (types.v[f.type].kind == TY_PTR) check_ptr_arg(args[i], f.type, str_of(name));
				else check_value(args[i], f.type, type_is_own(f.type) ? MV_MOVE : MV_BORROW);
			}
			free(args);
			node_aux[n] = rec;
			return set_type(n, types.v[bt].b);
		}
		if (d < 0) {
			d = module_lookup(cur_mod, name);
			if (d >= 0 && call_nargs && decls.v[d].kind == D_FN && !(decls.v[d].flags & DF_BUILTIN) && !is_op_name(name) && !is_prelude_mod(cur_mod)) d = prelude_or_own(name, d, NT(callee));
			if (d == -2) { check_args_loose(0, 0); return set_type(n, T_BAD_ID); }
		}
		if (d < 0 && (d = module_lookup(prelude_string_mod, name)) >= 0 && (decls.v[d].flags & DF_BUILTIN)) d = -1;   /* the prelude's free functions: fixed, hex */
		if (d < 0 && is_op_name(name) && call_nargs > 0) {
			/* peeking checks the argument, and a call inside it gathers its own into argbuf: keep ours */
			u32 cn0 = call_nargs, *keep = xrealloc(NULL, (cn0 + 1) * sizeof *keep);
			memcpy(keep, call_args, cn0 * sizeof *keep);
			TypeId rt0 = recv_type_peek(keep[0]);
			argbuf.n = 0; for (u32 i = 0; i < cn0; i++) vpush(argbuf, keep[i]);
			call_args = argbuf.v; call_nargs = cn0;
			free(keep);
			d = module_lookup(cur_mod, op_key(name, type_nominal(rt0)));
			if (d < 0) d = op_fallback(cur_mod, name, rt0);
		}
		if (fnptr_decl(d)) return check_fnptr_call(n, callee, exp);
		if (d >= 0 && (decls.v[d].flags & DF_BUILTIN) && toks.v[decls.v[d].tok].mod == cur_mod) d = -1;   /* std/array calling its own push: the builtin */
		if (d >= 0) {
			Decl *dd = &decls.v[d];
			if (dd->kind == D_FN && (dd->flags & DF_BUILTIN)) { builtin_fn_misuse(n, (u32)d); return set_type(n, T_BAD_ID); }
			if (dd->kind == D_FN || dd->kind == D_EXTERN) { node_ref[callee] = (u32)d; in_unsafe = mark; return finish_user_call(n, (u32)d, exp); }
			error_at(NT(callee), "%s is not a function", str_of(name));
			check_args_loose(0, 0);
			return set_type(n, T_BAD_ID);
		}
		for (int b = 1; b < BI_COUNT; b++) if (bi_ids[b] == name && b != BI_MOVE_OUT && b != BI_SLICE) { node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)b; in_unsafe = mark; return check_builtin(n, b, exp); }
		if ((d = prelude_fn(name)) >= 0) {
			if (call_nargs) d = prelude_by_arg(name, d);
			if (parsed_use && call_nargs) d = prelude_or_use(name, d);
			node_ref[callee] = (u32)d; in_unsafe = mark; return finish_user_call(n, (u32)d, exp);
		}
		if (parsed_use && (d = use_lookup(cur_mod, name, NT(callee))) >= 0) return call_used(n, callee, (u32)d, exp, mark);
		if (!strcmp(str_of(name), "with_cap") || !strcmp(str_of(name), "with_len"))
			error_at(NT(callee), "%s is a constructor: write Type.%s(n), as in Array(T).%s(n)", str_of(name), str_of(name), str_of(name));
		else if (!strcmp(str_of(name), "str")) error_at(NT(callee), "number to text: write fmt(value)");
		else if (parse_habit(str_of(name))) error_at(NT(callee), "unknown function %s: write s.%s(), which gives %s", str_of(name), parse_habit(str_of(name)), parse_habit(str_of(name))[6] == 'i' ? "?int" : "?f64");
		else { const char *hint = module_function_hint(name, NONE); error_at(NT(callee), "unknown function %s%s", str_of(name), *hint ? hint : did_you_mean(name, NEAR_FN, cur_mod)); }
		check_args_loose(0, 0);
		return set_type(n, T_BAD_ID);
	}
	if (NK(callee) == N_QUAL && NA(callee) == bi_mem_ns && module_lookup(cur_mod, NA(callee)) < 0) {
		/* the builtin namespace mem::, no import needed; an imported module named mem wins */
		int mb = mem_builtin(NB(callee));
		if (!mb) {
			error_at(NT(callee), "mem has no function %s", str_of(NB(callee)));
			check_args_loose(0, 0);
			return set_type(n, T_BAD_ID);
		}
		node_cfl[n] |= C_BUILTIN; node_ref[n] = (u32)mb; in_unsafe = mark;
		return check_builtin(n, mb, exp);
	}
	if (NK(callee) == N_QUAL) {
		u32 m = lookup_import(cur_mod, NA(callee), NT(callee));
		if (m == NONE) return set_type(n, T_BAD_ID);
		int d = module_lookup(m, NB(callee));
		if (d >= 0 && decls.v[d].kind == D_STATIC && fnptr_decl(d)) { visible((u32)d, NT(callee)); return check_fnptr_call(n, callee, exp); }
		if (d < 0 || (decls.v[d].kind != D_FN && decls.v[d].kind != D_EXTERN)) {
			error_at(NT(callee), "%s has no function %s%s", str_of(NA(callee)), str_of(NB(callee)), did_you_mean(NB(callee), NEAR_FN, m));
			return set_type(n, T_BAD_ID);
		}
		visible((u32)d, NT(callee));
		if (decls.v[d].flags & DF_BUILTIN) {
			if (!builtin_by_module_ok((u32)d)) { builtin_fn_misuse(n, (u32)d); return set_type(n, T_BAD_ID); }
			node_ref[callee] = (u32)d;
			return call_builtin_decl(n, (u32)d, exp, mark, 0);
		}
		node_ref[callee] = (u32)d;
		in_unsafe = mark;
		return finish_user_call(n, (u32)d, exp);
	}
	/* any other expression: a call, a field, an element or a deref holding a *fn */
	return check_fnptr_call(n, callee, exp);
}

static TypeId check_constructor(u32 n, u32 tyref, TypeId exp) {
	if (NF(n) & F_TARGS) error_at(NT(n), "a type's arguments go in parentheses, Pair(int, Str), not brackets");
	u32 gd = generic_type_decl(NA(tyref));
	TypeId t;
	if (gd != NONE) {
		/* inferring peeks at the arguments, and a nested call gathers its own into call_args: keep ours */
		u32 cn0 = call_nargs, *keep = xrealloc(NULL, (cn0 + 1) * sizeof *keep);
		memcpy(keep, call_args, cn0 * sizeof *keep);
		t = infer_constructor(NA(tyref), gd, keep, cn0, exp);
		argbuf.n = 0; for (u32 i = 0; i < cn0; i++) vpush(argbuf, keep[i]);
		call_args = argbuf.v; call_nargs = cn0;
		free(keep);
	} else t = NK(NA(tyref)) == N_TY_RESOLVED ? NA(NA(tyref)) : resolve_type_name(NA(tyref), 1);
	set_type(tyref, t);
	Type *ty = &types.v[t];
	if (ty->kind == TY_BAD) { check_args_loose(0, 0); return set_type(n, T_BAD_ID); }
	if (ty->kind == TY_STRING) {
		error_at(NT(n), "to format a value as text, write fmt(value); an empty String buffer is made with String.with_cap(n)");
		check_args_loose(0, 0); return set_type(n, T_BAD_ID);
	}
	if (type_payloadless(t) && call_nargs == 1 && NK(call_args[0]) != N_NAMED) {
		/* Color(n): the variant whose tag is n, checked like u8(x); the call becomes that conversion */
		u32 a = call_args[0];
		TypeId at = check_value(a, T_INT_ID, MV_BORROW);
		if (!type_is_int(at) && types.v[at].kind != TY_BAD) error_at(NT(a), "%s(n) takes the tag number, an integer, not %s", type_str(t), type_str(at));
		type_layout(t, NT(n));
		u32 tn = mk_node(N_TY_RESOLVED, 0, 0, NT(n), t, 0);
		NK(n) = N_CAST; NX(n) = 3; nodes.v[n].a = tn; nodes.v[n].b = a;
		return set_type(n, t);
	}
	if (ty->kind != TY_STRUCT && ty->kind != TY_STR && ty->kind != TY_ARRAY && ty->kind != TY_MAP) { error_at(NT(n), "%s cannot be constructed this way", type_str(t)); return set_type(n, T_BAD_ID); }
	type_layout(t, NT(n));
	u32 nf = types.v[t].count;
	if (types.v[t].decl != NONE && decls.v[types.v[t].decl].mod != cur_mod) {
		/* from another module a literal needs every field pub */
		char names[256]; size_t l = 0; names[0] = 0;
		for (u32 i = 0; i < nf; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			if (f.priv && l < sizeof names - 64) l += (size_t)snprintf(names + l, sizeof names - l, "%s%s", l ? ", " : "", str_of(f.name));
		}
		if (l) {
			error_at(NT(n), "%s has private fields (%s), build it with a function from its module", type_str(t), names);
			u32 na = call_nargs, *c = xrealloc(NULL, (na + 1) * sizeof *c);   /* the values still get their own errors */
			memcpy(c, call_args, na * sizeof *c);
			for (u32 i = 0; i < na; i++) check_expr(NK(c[i]) == N_NAMED ? NA(c[i]) : c[i], NONE);
			free(c);
			return set_type(n, T_BAD_ID);
		}
	}
	u32 res_small[64], *res = nf <= 64 ? res_small : xrealloc(NULL, nf * sizeof *res);   /* any number of fields */
	for (u32 i = 0; i < nf; i++) res[i] = NONE;
	int single = (types.v[t].flags & TF_VARIANT) && nf == 1 && tfields.v[types.v[t].fields].name == S_value;
	int bad_name = 0;   /* a misnamed field is the one then missing: one error */
	for (u32 i = 0; i < call_nargs; i++) {
		u32 a = call_args[i];
		if (NK(a) != N_NAMED) {
			if (single && i == 0) { res[0] = a; continue; }
			error_at(NT(a), "a %s literal names every field: %s(field = value)", type_str(t), type_str(t));
			continue;
		}
		int idx = -1; tfield_type(t, TOKSTR(NT(a)), NULL, &idx);
		if (idx < 0) { error_at(NT(a), "%s has no field %s%s", type_str(t), str_of(TOKSTR(NT(a))), near_field(t, TOKSTR(NT(a)))); bad_name = 1; continue; }
		if (res[idx] != NONE) { error_at(NT(a), "field %s given twice", str_of(TOKSTR(NT(a)))); continue; }
		res[idx] = NA(a);
	}
	for (u32 i = 0; i < nf; i++) {
		TField f = tfields.v[types.v[t].fields + i];
		if (res[i] == NONE) { if (!bad_name) error_at(NT(n), "%s literal is missing %s", type_str(t), str_of(f.name)); continue; }
		TypeId vt = check_value(res[i], f.type, type_is_own(f.type) ? MV_MOVE : MV_BORROW);
		check_launder(res[i], vt, NT(res[i]));
	}
	u32 rec = extra.n;
	for (u32 i = 0; i < nf; i++) vpush(extra, res[i]);
	if (res != res_small) free(res);
	node_aux[n] = rec;
	node_ref[n] = NONE;
	return set_type(n, t);
}

/* ---- builtins ---- */

static TypeId arith_unify(u32 a, TypeId ta, u32 b, TypeId tb, u32 tok) {
	if (ta == tb) return ta;
	if (types.v[ta].kind == TY_BAD || types.v[tb].kind == TY_BAD) return T_BAD_ID;
	if (types.v[ta].kind == TY_NEVER) return tb;
	if (types.v[tb].kind == TY_NEVER) return ta;
	if (type_is_num(ta) && type_is_num(tb)) {
		if (widen_ok(ta, tb)) { node_conv[a] = tb; return tb; }
		if (widen_ok(tb, ta)) { node_conv[b] = ta; return ta; }
	}
	error_at(tok, "mixed types %s and %s, use #cast", type_str(ta), type_str(tb));
	return T_BAD_ID;
}

static int is_untyped(u32 b);

/* an operand: the hint types a literal or an untyped constant, nothing is converted yet */
static TypeId check_operand(u32 n, TypeId hint) {
	TypeId t = check_expr(n, is_untyped(n) || NK(n) == N_IDENT || NK(n) == N_QUAL ? hint : NONE);
	if (reach && type_is_own(t) && !is_place(n) && NK(n) != N_MARK) error_at(NT(n), "result not consumed");
	return t;
}

/* check two operands, the literal one after the other so it takes its type; ta is the left one's type
   when it was checked already (NONE otherwise) */
static TypeId check_pair(u32 a, TypeId ta, u32 b, TypeId exp, u32 tok) {
	TypeId tb;
	if (ta != NONE) tb = check_operand(b, type_is_num(ta) ? ta : NONE);
	else if (is_untyped(a) && is_untyped(b)) { ta = check_operand(a, lit_target(exp)); tb = check_operand(b, lit_target(exp) != NONE ? lit_target(exp) : ta); }
	else if (is_untyped(a)) { tb = check_operand(b, lit_target(exp)); ta = check_operand(a, type_is_num(tb) ? tb : NONE); }
	else { ta = check_operand(a, lit_target(exp)); tb = check_operand(b, type_is_num(ta) ? ta : NONE); }
	/* an int literal next to a float operand becomes a float literal of that type */
	return arith_unify(a, ta, b, tb, tok);
}

static int op_overloadable(TypeId t);
static u32 lookup_op(const char *fn, TypeId ta);

/* ---- printing: print, println, eprintln, fmt and panic take values and write each through its op_fmt ---- */
u32 pr_writer_type = NONE;
static StrId S_op_fmt;

static void print_init(void) {
	if (pr_writer_type != NONE) return;
	S_op_fmt = intern_c("op_fmt");
	int d = module_lookup(prelude_string_mod, intern_c("Writer"));
	if (d >= 0) pr_writer_type = decls.v[d].type;
}

/* op_fmt(x: T, w: *mut Writer) with no result */
static int op_fmt_shape_ok(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	if (s->np != 2 || s->ret != T_NOTHING_ID) return 0;
	TypeId w = sparams.v[s->pstart + 1].type;
	return types.v[w].kind == TY_PTR && types.v[w].b && types.v[w].a == pr_writer_type;
}

/* ---- the default printing: a value with no op_fmt prints as source would write it ---- */
VecU32 deffmt_types, deffmt_first, deffmt_ops;
VecU32 sort_cmps;   /* pairs: a sort call node, the element type's op_cmp it orders by */
u8 *deffmt_live;
static u32 deffmt_of(TypeId t);

/* how a part of a composite prints (a field, an element, a payload): as at the top, except a Str quoted,
   and everything has some text; NONE for what has none (a #block) */
static u32 part_op(TypeId t) {
	Type *ty = &types.v[t];
	if (type_is_int(t)) return PR_BI | (type_is_signed(t) || ty->size < 8 ? PR_INT : PR_U64);
	switch (ty->kind) {
	case TY_F64: return PR_BI | PR_F64;
	case TY_F32: return PR_BI | PR_F32;
	case TY_BOOL: return PR_BI | PR_BOOL;
	case TY_STR: case TY_STRING: return PR_BI | PR_QSTR;
	case TY_PTR: return PR_BI | PR_HEX;
	case TY_FNPTR: return PR_BI | PR_FN;
	case TY_HANDLE: return PR_BI | PR_HANDLE;
	case TY_THREAD: case TY_CHANNEL: case TY_POOL: return PR_BI | PR_OPAQUE;
	default: break;
	}
	u32 d = op_overloadable(t) ? lookup_op("op_fmt", t) : NONE;
	if (d != NONE && op_fmt_shape_ok(d)) { mark_fn_used(d); return d; }
	/* a name alone: a payload-less enum and its variants (Green), an error (NotFound); a variant of an enum
	   with payloads prints qualified, Packet.Empty, through the default printer */
	if (type_payloadless(t) || ty->kind == TY_ERRSET || (ty->kind == TY_STRUCT && (ty->flags & TF_ERROR) && ty->count == 0)) return PR_NAME;
	if (ty->kind == TY_STRUCT && (ty->flags & TF_VARIANT) && ty->count == 0 && type_payloadless(ty->a)) return PR_NAME;
	switch (ty->kind) {
	case TY_STRUCT: case TY_UNION: case TY_OPT: case TY_RESULT: case TY_ARRAY: case TY_SLICE: case TY_FIXED: case TY_MAP: return deffmt_of(t);
	default: return NONE;
	}
}

/* PR_DEF | k for t, registered with the ops of its parts the first time: the fields of a struct, each variant
   of an enum (a variant prints as the struct it is), the payload of ?T, ok and err, the element, key and value */
static u32 deffmt_of(TypeId t) {
	for (u32 k = 0; k < deffmt_types.n; k++) if (deffmt_types.v[k] == t) return PR_DEF | k;
	u32 k = deffmt_types.n;
	vpush(deffmt_types, t); vpush(deffmt_first, NONE);   /* registered first: a part may be t itself again */
	u32 n = deffmt_nparts(t), *ops = xcalloc((n + 1) * sizeof *ops);
	for (u32 i = 0; i < n; i++) {
		TypeId pt;
		switch (types.v[t].kind) {
		case TY_STRUCT: pt = tfields.v[types.v[t].fields + i].type; break;
		case TY_UNION: pt = tfields.v[types.v[t].fields + i].type; break;
		case TY_RESULT: case TY_MAP: pt = i ? types.v[t].b : types.v[t].a; break;
		default: pt = types.v[t].a; break;
		}
		ops[i] = types.v[t].kind == TY_UNION ? deffmt_of(pt) : part_op(pt);
	}
	deffmt_first.v[k] = deffmt_ops.n;
	for (u32 i = 0; i < n; i++) vpush(deffmt_ops, ops[i]);
	free(ops);
	return PR_DEF | k;
}

/* how a value of type t prints: PR_BI | kind for the builtin types, whose text codegen makes in place;
   the type's own op_fmt otherwise; PR_NAME for a payload-less enum, whose tag's name is printed; PR_DEF | k
   for the rest, printed as source writes it; NONE after an error */
static u32 fmt_decl_for(TypeId t, u32 tok) {
	Type *ty = &types.v[t];
	if (ty->kind == TY_BAD) return NONE;
	if (type_is_int(t)) return PR_BI | (type_is_signed(t) || ty->size < 8 ? PR_INT : PR_U64);
	if (ty->kind == TY_F64) return PR_BI | PR_F64;
	if (ty->kind == TY_F32) return PR_BI | PR_F32;
	if (ty->kind == TY_BOOL) return PR_BI | PR_BOOL;
	if (ty->kind == TY_STR || ty->kind == TY_STRING) return PR_BI | PR_STR;
	if (ty->kind == TY_PTR) return PR_BI | PR_HEX;
	u32 d = op_overloadable(t) ? lookup_op("op_fmt", t) : NONE;   /* a variant value finds its enum's */
	if (d != NONE) {
		if (!op_fmt_shape_ok(d)) { error_at(tok, "op_fmt for %s must be op_fmt(x: %s, w: *mut Writer) with no result", type_str(t), type_str(t)); return NONE; }
		mark_fn_used(d);
		return d;
	}
	u32 op = part_op(t);
	if (op == NONE) error_at(tok, "%s cannot be formatted", type_str(t));
	return op;
}

/* ops gets the op_fmt of each argument; a nested print inside an argument has its own */
static void check_print_args(u32 *call_args, u32 call_nargs, u32 *ops) {
	print_init();
	for (u32 i = 0; i < call_nargs; i++) {
		u32 a = call_args[i];
		TypeId t = check_value(a, NONE, MV_BORROW);
		ops[i] = fmt_decl_for(t, NT(a));
	}
}

/* ---- power assert: a failing assert shows the value of each named part of its condition ----
   The record after an assert's arguments: [condition text, n, then per part: node, op_fmt, conditional, text].
   A part is an operand of a comparison, a name, a field, a call or an index; conditional when an and/or
   may skip it. Each part's node gets C_CAPTURE, and gen keeps its value as it is computed. */
#define ACAP_MAX 32
typedef struct { u32 node, op, cond, text; } ACap;
typedef struct { ACap v[ACAP_MAX]; u32 n; u32 root; } ACaps;

static int tok_real(u32 t) { return t < toks.n && t >= mods.v[toks.v[t].mod].tok_first && t < mods.v[toks.v[t].mod].tok_end; }
static void span_tok(u32 t, u32 *lo, u32 *hi) {
	if (!tok_real(t)) return;   /* the checker's own tokens, from a rewrite */
	if (*lo == NONE || t < *lo) *lo = t;
	if (*hi == NONE || t > *hi) *hi = t;
}
/* the first and last token of the expression n, for the kinds a condition holds */
static void span_of(u32 n, u32 *lo, u32 *hi) {
	if (n == NONE) return;
	span_tok(NT(n), lo, hi);
	switch (NK(n)) {
	case N_QUAL: span_tok(NT(n) - 2, lo, hi); break;   /* NT is the name after mod:: */
	case N_FIELDX: case N_UN: case N_MARK: case N_ADDR: case N_DEREF: case N_NAMED: case N_UNSAFE: span_of(NA(n), lo, hi); break;
	case N_ORELSE: span_of(NA(n), lo, hi); if (extra.v[NB(n)] == ORELSE_EXPR) span_of(extra.v[NB(n) + 2], lo, hi); break;
	case N_INDEX: case N_BIN: span_of(NA(n), lo, hi); span_of(NB(n), lo, hi); break;
	case N_CAST: span_of(NB(n), lo, hi); break;
	case N_IN: span_of(NA(n), lo, hi); span_of(NB(n), lo, hi); break;
	case N_IF: span_of(NA(n), lo, hi); if (NB(n) != NONE) { span_of(extra.v[NB(n)], lo, hi); span_of(extra.v[NB(n) + 1], lo, hi); } break;
	case N_CALL: case N_DOTCALL: {
		span_of(NA(n), lo, hi);
		u32 rec = NB(n), na = extra.v[rec];
		for (u32 i = 0; i < na; i++) if (NK(extra.v[rec + 1 + i]) != N_BLOCKEXPR) span_of(extra.v[rec + 1 + i], lo, hi);   /* a block's braces stay out */
		break;
	}
	}
}
static int tk_open(u32 t) { int k = toks.v[t].kind; return k == T_LPAREN || k == T_LBRACK; }
static int tk_close(u32 t) { int k = toks.v[t].kind; return k == T_RPAREN || k == T_RBRACK; }
/* the source text of n: its tokens, widened to the brackets they leave open; whole: up to the
   comma or bracket that ends the argument n is */
static StrId node_text(u32 n, int whole) {
	u32 lo = NONE, hi = NONE;
	span_of(n, &lo, &hi);
	if (lo == NONE) return NONE;
	Module *m = &mods.v[toks.v[lo].mod];
	int depth = 0, unopened = 0;
	for (u32 t = lo; t <= hi; t++) {
		if (tk_open(t)) depth++;
		else if (tk_close(t)) { if (depth) depth--; else unopened++; }
	}
	while (unopened && lo > m->tok_first) { lo--; if (tk_close(lo)) unopened++; else if (tk_open(lo)) unopened--; }
	/* a call without arguments has no token inside its parentheses */
	if (!depth && (NK(n) == N_CALL || NK(n) == N_DOTCALL) && hi + 1 < m->tok_end && toks.v[hi + 1].kind == T_LPAREN) { hi++; depth++; }
	while (depth && hi + 1 < m->tok_end) { hi++; if (tk_open(hi)) depth++; else if (tk_close(hi)) depth--; }
	if (whole) {
		depth = tk_open(lo) || toks.v[lo].kind == T_LBRACE;
		for (hi = lo; hi + 1 < m->tok_end; hi++) {
			u32 t = hi + 1;
			int k = toks.v[t].kind;
			if (tk_open(t) || k == T_LBRACE) depth++;
			else if (tk_close(t) || k == T_RBRACE) { if (!depth) break; depth--; }
			else if (!depth && (k == T_COMMA || k == T_NL)) break;
		}
	}
	u32 a = toks.v[lo].off, b = toks.v[hi].off + tok_len(hi);
	if (b <= a || b > m->src_len) return NONE;
	/* a condition over several lines reads as one: a line break and the indent after it are one space */
	char small[256], *buf = b - a < sizeof small ? small : xrealloc(NULL, b - a);
	u32 k = 0;
	for (u32 i = a; i < b; i++) {
		char ch = m->src[i];
		if (ch == '\n' || ch == '\r') {
			while (k && (buf[k - 1] == ' ' || buf[k - 1] == '\t')) k--;
			while (i + 1 < b && (m->src[i + 1] == ' ' || m->src[i + 1] == '\t' || m->src[i + 1] == '\n' || m->src[i + 1] == '\r')) i++;
			if (k && buf[k - 1] != '(' && buf[k - 1] != '[') buf[k++] = ' ';
			continue;
		}
		buf[k++] = ch;
	}
	if (k && buf[k - 1] == ' ') k--;
	StrId r = intern(buf, k);
	if (buf != small) free(buf);
	return r;
}

static int is_cmp_op(int op) { return op == T_EQEQ || op == T_NE || op == T_LT || op == T_LE || op == T_GT || op == T_GE; }
static int is_oprewrite(u32 n) { return NK(n) == N_DOTCALL && (node_cfl[n] & C_USERIDX); }
static void acap_add(ACaps *c, u32 n, u32 cond) {
	if (n == NONE || n == c->root || c->n == ACAP_MAX) return;
	switch (NK(n)) {
	case N_INT: case N_FLOAT: case N_STR: case N_EMBED: case N_CHAR: case N_BOOL: case N_BLOCKEXPR: case N_TYPEREF: return;
	case N_ORELSE: if (extra.v[NB(n)] != ORELSE_EXPR) return; break;
	}
	if ((node_cfl[n] & C_FOLD) && NK(n) != N_IDENT && NK(n) != N_QUAL) return;
	for (u32 i = 0; i < c->n; i++) if (c->v[i].node == n) return;
	c->v[c->n++] = (ACap){n, NONE, cond, NONE};
}
/* the operands of each comparison, seen through and, or and not */
static void acap_sides(ACaps *c, u32 n, u32 cond) {
	if (NK(n) == N_BIN && (NX(n) == T_AND || NX(n) == T_OR)) { acap_sides(c, NA(n), cond); acap_sides(c, NB(n), 1); return; }
	if (NK(n) == N_UN && NX(n) == T_NOT) { acap_sides(c, NA(n), cond); return; }
	if (NK(n) == N_BIN && is_cmp_op(NX(n))) {
		if (is_oprewrite(NA(n))) n = NA(n);   /* a < b on a type with op_cmp: op_cmp(a, b) < 0 */
		else { acap_add(c, NA(n), cond); acap_add(c, NB(n), cond); return; }
	}
	if (is_oprewrite(n)) {   /* a == b on a type with op_eq */
		u32 rec = NB(n);
		acap_add(c, NA(n), cond);
		if (extra.v[rec]) acap_add(c, extra.v[rec + 1], cond);
	}
}
/* a name followed by fields: shown whole, not piece by piece */
static int is_path(u32 n) { while (NK(n) == N_FIELDX) n = NA(n); return NK(n) == N_IDENT || NK(n) == N_QUAL; }
static void acap_walk(ACaps *c, u32 n, u32 cond) {
	if (n == NONE) return;
	if (node_cfl[n] & C_FOLD) { acap_add(c, n, cond); return; }
	switch (NK(n)) {
	case N_IDENT: case N_QUAL: if (!(node_cfl[n] & (C_FNADDR | C_BUILTIN))) acap_add(c, n, cond); return;
	case N_FIELDX: acap_add(c, n, cond); if (!is_path(NA(n))) acap_walk(c, NA(n), cond); return;
	case N_INDEX: acap_add(c, n, cond); acap_walk(c, NA(n), cond); acap_walk(c, NB(n), cond); return;
	case N_DEREF: acap_add(c, n, cond); if (node_cfl[n] & C_USERIDX) acap_walk(c, NA(n), cond); return;
	case N_CALL: case N_DOTCALL: {
		/* fmt calls made from "a ${x}" and the checker's operator calls show their pieces only */
		if (!(NK(n) == N_CALL && NX(n) == CALL_ISTR) && !is_oprewrite(n) && !(node_cfl[n] & C_FNCALL)) acap_add(c, n, cond);
		if (NK(n) == N_DOTCALL) acap_walk(c, NA(n), cond);
		u32 rec = NB(n), na = extra.v[rec];
		for (u32 i = 0; i < na; i++) acap_walk(c, extra.v[rec + 1 + i], cond);
		return;
	}
	case N_BIN: acap_walk(c, NA(n), cond); acap_walk(c, NB(n), cond || NX(n) == T_AND || NX(n) == T_OR); return;
	case N_UN: case N_NAMED: case N_UNSAFE: case N_ORELSE: acap_walk(c, NA(n), cond); return;
	case N_CAST: acap_walk(c, NB(n), cond); return;
	case N_MARK: if (!(NX(n) & MARK_OWN)) acap_walk(c, NA(n), cond); return;   /* a moved value is gone */
	case N_ADDR: if (!(NF(n) & F_MUT)) acap_walk(c, NA(n), cond); return;     /* and a lent one may change */
	}
}
/* fmt_decl_for without its errors: NONE when t does not print */
static u32 fmt_probe(TypeId t, u32 tok) {
	int k = types.v[t].kind;
	if (k == TY_BAD || k == TY_NOTHING || k == TY_NEVER || k == TY_NONE_LIT || k == TY_BLOCK || k == TY_TPARAM) return NONE;
	if (n_errors > MAX_ERRORS - 10) return NONE;   /* a quiet probe must not reach the limit */
	int q = errors_quiet, dc = diag_collect, ne = n_errors;
	errors_quiet = 1; diag_collect = 0;
	u32 op = fmt_decl_for(t, tok);
	if (n_errors != ne) op = NONE;
	errors_quiet = q; diag_collect = dc; n_errors = ne;
	return op;
}
/* assert(cond) and assert(cond, msg): store_args, then the record; store_args itself stays with its one caller */
static u32 *assert_record(u32 cond);
static __attribute__((noinline)) TypeId check_assert(u32 n, const u32 *args, u32 nargs) {
	check_value(args[0], T_BOOL_ID, MV_BORROW);
	if (nargs == 2) check_value(args[1], T_STR_ID, MV_BORROW);
	u32 *rec = assert_record(args[0]);
	node_aux[n] = extra.n;
	vpush(extra, nargs);
	for (u32 i = 0; i < nargs; i++) vpush(extra, args[i]);
	for (u32 i = 0; i < 2 + 4 * rec[1]; i++) vpush(extra, rec[i]);
	free(rec);
	return set_type(n, T_NOTHING_ID);
}
/* the record that follows the assert's arguments, built before them, pushed after */
static __attribute__((cold, noinline)) u32 *assert_record(u32 cond) {
	print_init();
	ACaps *c = xcalloc(sizeof *c);
	c->root = cond;
	acap_sides(c, cond, 0);
	acap_walk(c, cond, 0);
	StrId ctext = node_text(cond, 1);
	u32 *r = xrealloc(NULL, (2 + 4 * c->n) * sizeof *r), k = 0;
	r[0] = ctext;
	for (u32 i = 0; i < c->n && pr_writer_type != NONE; i++) {
		ACap a = c->v[i];
		a.text = node_text(a.node, 0);
		if (a.text == NONE || a.text == ctext) continue;
		int dup = 0;
		for (u32 j = 0; j < k; j++) if (r[2 + 4 * j + 3] == a.text) dup = 1;
		if (dup) continue;
		a.op = fmt_probe(node_type[a.node], NT(a.node));
		if (a.op == NONE) continue;
		node_cfl[a.node] |= C_CAPTURE;
		r[2 + 4 * k] = a.node; r[2 + 4 * k + 1] = a.op; r[2 + 4 * k + 2] = a.cond; r[2 + 4 * k + 3] = a.text;
		k++;
	}
	r[1] = k;
	free(c);
	return r;
}

static TypeId float_arg(u32 a, TypeId exp) {
	TypeId t = check_value(a, lit_target(exp) != NONE && type_is_float(lit_target(exp)) ? lit_target(exp) : (is_lit(a) ? T_F64_ID : NONE), MV_BORROW);
	if (type_is_int(t)) { coerce(a, t, T_F64_ID, NT(a)); return T_F64_ID; }
	if (!type_is_float(t) && types.v[t].kind != TY_BAD) error_at(NT(a), "expected a float, found %s", type_str(t));
	return t;
}

static TypeId store_args(u32 n, TypeId t) {
	u32 rec = extra.n;
	vpush(extra, call_nargs);
	for (u32 i = 0; i < call_nargs; i++) vpush(extra, call_args[i]);
	node_aux[n] = rec;
	return set_type(n, t);
}

static int argc_is_(u32 n, u32 want, const char *name, u32 *call_args, u32 call_nargs) {
	if (call_nargs != want) { error_at(NT(n), "%s takes %u argument%s", name, want, want == 1 ? "" : "s"); for (u32 i = 0; i < call_nargs; i++) check_expr(call_args[i], NONE); return 0; }
	return 1;
}

#define argc_is(n, w, nm) argc_is_(n, w, nm, A, cn)
static TypeId check_builtin(u32 n, int bi, TypeId exp) {
	if ((NF(n) & F_TARGS) && bi != BI_MEM_ALLOC && bi != BI_MEM_ALLOC_ZEROED) error_at(NT(n), "%s is not generic, it takes no type arguments", str_of(bi_ids[bi]));
	const char *nm = bi_names[bi];
	int unsafe_here = in_unsafe;
	in_unsafe = 0;
	u32 *A;
	u32 cn = call_nargs;
	if (cn > 32) { error_at(NT(n), "more than 32 arguments to %s is not supported", nm); return set_type(n, T_BAD_ID); }
	u32 local[32]; for (u32 i = 0; i < cn; i++) local[i] = call_args[i];
	u32 print_ops[32]; int printing = 0;
	if (bi == BI_PRINT || bi == BI_PRINTLN || bi == BI_EPRINTLN || bi == BI_FMT || bi == BI_PANIC) {
		/* an interpolated string among the values is spliced in: println("x = ${x}") builds no String */
		u32 flat[32], fn_ = 0; int grew = 0;
		for (u32 i = 0; i < cn; i++) {
			u32 a = local[i];
			if (NK(a) == N_CALL && NX(a) == CALL_ISTR) {
				u32 rec = NB(a), na = extra.v[rec];
				for (u32 j = 0; j < na; j++) { if (fn_ < 32) flat[fn_] = extra.v[rec + 1 + j]; fn_++; }
				grew = 1;
			} else { if (fn_ < 32) flat[fn_] = a; fn_++; }
		}
		if (grew) {
			if (fn_ > 32) { error_at(NT(n), "more than 32 values to %s, the pieces of its strings included, is not supported", nm); return set_type(n, T_BAD_ID); }
			cn = fn_; memcpy(local, flat, cn * sizeof *local);
		}
	}
	A = local;
	TypeId r = T_NOTHING_ID;
	cont_more = cn > 1;
	switch (bi) {
	case BI_PUSH: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (types.v[c].kind == TY_ARRAY) {
			TypeId et = types.v[c].a;
			TypeId vt = check_value(A[1], et, type_is_own(et) ? MV_MOVE : MV_BORROW);
			check_launder(A[1], vt, NT(A[1]));
			int e1 = n_errors;
			check_escape(A[1], vt, place_root_depth(NK(A[0]) == N_ADDR ? NA(A[0]) : A[0]), NT(A[1])); check_stack_escape(A[1], vt, NONE, NT(A[1]));
			if (n_errors == e1) check_fresh_push(A[0], A[1], vt);
		} else if (types.v[c].kind == TY_STRING) {
			check_value(A[1], T_U8_ID, MV_BORROW);
		} else if (types.v[c].kind != TY_BAD) error_at(NT(n), "no push for %s: push takes an Array or a String", type_str(node_type[A[0]]));
		break;
	}
	case BI_POP: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (types.v[c].kind != TY_ARRAY) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "pop needs an Array"); r = T_BAD_ID; }
		else r = type_opt(types.v[c].a);
		break;
	}
	case BI_LEN: case BI_CAP: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 0, nm);
		int k = types.v[c].kind;
		if (k != TY_ARRAY && k != TY_STRING && k != TY_MAP && !(k == TY_STR && bi == BI_LEN) && !((k == TY_FIXED || k == TY_SLICE) && bi == BI_LEN) && k != TY_BAD) error_at(NT(n), "%s of %s", nm, type_str(c));
		r = T_INT_ID;
		break;
	}
	case BI_CLEAR: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		int k = types.v[c].kind;
		if (k == TY_ARRAY && type_is_own(types.v[c].a)) error_at(NT(n), "no clear for %s: elements are own, use drain", type_str(c));
		else if (k == TY_MAP && type_is_own(types.v[c].b)) error_at(NT(n), "no clear for %s: values are own", type_str(c));
		else if (k != TY_ARRAY && k != TY_STRING && k != TY_MAP && k != TY_BAD) error_at(NT(n), "clear of %s", type_str(c));
		break;
	}
	case BI_AT: case BI_AT_MUT: case BI_GET: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], bi == BI_AT_MUT, nm);
		int k = types.v[c].kind;
		if (k == TY_MAP && bi == BI_GET) {
			check_value(A[1], types.v[c].a, MV_BORROW);
			if (type_is_own(types.v[c].b)) error_at(NT(n), "no get for %s: values are own, use get_ptr or remove", type_str(c));
			r = type_opt(types.v[c].b);
			break;
		}
		if (k != TY_ARRAY && k != TY_SLICE) { if (k != TY_BAD) error_at(NT(n), "%s needs an Array or a Slice, not %s", nm, type_str(c)); check_value(A[1], T_INT_ID, MV_BORROW); r = T_BAD_ID; break; }
		check_value(A[1], T_INT_ID, MV_BORROW);
		TypeId et = types.v[c].a;
		if (bi == BI_GET && type_is_own(et)) error_at(NT(n), "no get for %s: elements are own, use at or pop", type_str(c));
		r = bi == BI_GET ? et : type_ptr(et, bi == BI_AT_MUT);
		break;
	}
	case BI_SWAP_REMOVE: case BI_REMOVE_AT: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		check_value(A[1], T_INT_ID, MV_BORROW);
		if (types.v[c].kind != TY_ARRAY) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "%s needs an Array", nm); r = T_BAD_ID; }
		else r = types.v[c].a;
		break;
	}
	case BI_INSERT_AT: {
		if (!argc_is(n, 3, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		check_value(A[1], T_INT_ID, MV_BORROW);
		if (types.v[c].kind != TY_ARRAY) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "insert_at needs an Array"); break; }
		check_value(A[2], types.v[c].a, type_is_own(types.v[c].a) ? MV_MOVE : MV_BORROW);
		check_fresh_push(A[0], A[2], types.v[c].a);
		break;
	}
	case BI_RESIZE: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		check_value(A[1], T_INT_ID, MV_BORROW);
		if ((types.v[c].kind != TY_ARRAY && types.v[c].kind != TY_STRING) || (types.v[c].kind == TY_ARRAY && type_is_own(types.v[c].a)))
			if (types.v[c].kind != TY_BAD) error_at(NT(n), "resize needs an Array of plain elements or a String");
		break;
	}
	case BI_SLICE: {
		if (!argc_is(n, 3, nm)) return set_type(n, T_BAD_ID);
		/* (&mut a).slice(i, j) and (mut p).slice(i, j) give a writable view; a.slice(i, j) a read-only one */
		int wview = (NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT)) || (NK(A[0]) == N_MARK && NX(A[0]) == MARK_MUT);
		TypeId c = check_container_arg(A[0], wview, nm);
		check_value(A[1], T_INT_ID, MV_BORROW); check_value(A[2], T_INT_ID, MV_BORROW);
		int k = types.v[c].kind;
		if (k == TY_ARRAY || k == TY_FIXED || k == TY_SLICE) {
			/* a view of the elements: a Slice(T) sharing the buffer, no copy */
			if (type_is_own(types.v[c].a)) error_at(NT(n), "no slice of own elements");
			r = type_slice(types.v[c].a);
			type_seed_fields(r);
			if (!wview) node_cfl[n] |= C_RO;
		}
		else if (k == TY_STR || k == TY_STRING) { r = T_STR_ID; if (wview && k == TY_STR) error_at(NT(n), "nothing to mutate"); }
		else { if (k != TY_BAD) error_at(NT(n), "slice of %s", type_str(c)); r = T_BAD_ID; }
		break;
	}
	case BI_LAST: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 0, nm);
		if (types.v[c].kind != TY_ARRAY && types.v[c].kind != TY_SLICE) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "last needs an Array or a Slice"); r = T_BAD_ID; break; }
		if (type_is_own(types.v[c].a)) error_at(NT(n), "no last for own elements, use at");
		r = type_opt(types.v[c].a);
		break;
	}
	case BI_FREE: case BI_DRAIN: {
		error_at(NT(n), "%s hands out each element: write for x in %s(...) { ... }", nm, nm);
		for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
		r = T_BAD_ID; break;
	}
	case BI_PUT: {
		if (!argc_is(n, 3, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (types.v[c].kind != TY_MAP) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "put needs a Map"); check_expr(A[1], NONE); check_expr(A[2], NONE); r = T_BAD_ID; break; }
		check_value(A[1], types.v[c].a, MV_BORROW);
		TypeId vt = check_value(A[2], types.v[c].b, type_is_own(types.v[c].b) ? MV_MOVE : MV_BORROW);
		check_launder(A[2], vt, NT(A[2]));
		check_escape(A[1], types.v[c].a, place_root_depth(NK(A[0]) == N_ADDR ? NA(A[0]) : A[0]), NT(A[1])); check_stack_escape(A[1], types.v[c].a, NONE, NT(A[1]));
		check_escape(A[2], vt, place_root_depth(NK(A[0]) == N_ADDR ? NA(A[0]) : A[0]), NT(A[2])); check_stack_escape(A[2], vt, NONE, NT(A[2]));
		check_fresh_push(A[0], A[1], types.v[c].a);
		check_fresh_push(A[0], A[2], vt);
		r = type_opt(types.v[c].b);
		break;
	}
	case BI_HAS: case BI_REMOVE: case BI_GET_PTR: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], bi != BI_HAS, nm);
		if (types.v[c].kind != TY_MAP) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "%s needs a Map", nm); check_expr(A[1], NONE); r = T_BAD_ID; break; }
		check_value(A[1], types.v[c].a, MV_BORROW);
		r = bi == BI_HAS ? T_BOOL_ID : bi == BI_REMOVE ? type_opt(types.v[c].b) : type_opt(type_ptr(types.v[c].b, 1));
		break;
	}
	case BI_EQ: case BI_STARTS_WITH: case BI_ENDS_WITH: case BI_FIND: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		for (int i = 0; i < 2; i++) {
			TypeId t = check_value(A[i], NONE, MV_BORROW);
			if (types.v[t].kind == TY_STRING) coerce(A[i], t, T_STR_ID, NT(A[i]));
			else if (types.v[t].kind == TY_PTR && (types.v[types.v[t].a].kind == TY_STR)) { /* *Str is fine */ }
			else if (types.v[t].kind != TY_STR && types.v[t].kind != TY_BAD) error_at(NT(A[i]), "%s needs Str arguments, not %s", nm, type_str(t));
		}
		r = bi == BI_FIND ? type_opt(T_INT_ID) : T_BOOL_ID;
		break;
	}
	case BI_PUSH_STR: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (types.v[c].kind != TY_STRING && types.v[c].kind != TY_BAD) error_at(NT(n), "push_str needs a String");
		TypeId t = check_value(A[1], T_STR_ID, MV_BORROW); (void)t;
		break;
	}
	case BI_WRITE: {
		/* write(mut w, x): x printed into the Writer, as println would print it */
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		print_init();
		if (pr_writer_type != NONE) check_ptr_arg(A[0], type_ptr(pr_writer_type, 1), nm);
		print_ops[0] = NONE;
		check_print_args(A + 1, 1, print_ops + 1); printing = 1;
		break;
	}
	case BI_AS_STR: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 0, nm);
		if (!((types.v[c].kind == TY_ARRAY || types.v[c].kind == TY_SLICE) && types.v[c].a == T_U8_ID) && types.v[c].kind != TY_STRING && types.v[c].kind != TY_BAD) error_at(NT(n), "as_str needs an Array(u8), a Slice(u8) or a String");
		r = T_STR_ID; break;
	}
	case BI_STR_AS_BYTES: {
		/* the bytes as a read-only Slice(u8) sharing them: the same two words, so gen copies nothing */
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		check_value(A[0], T_STR_ID, MV_BORROW);
		r = type_slice(T_U8_ID);
		type_seed_fields(r);
		node_cfl[n] |= C_RO;
		break;
	}
	case BI_PARSE_INT: case BI_PARSE_FLOAT: case BI_TRIM: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		check_value(A[0], T_STR_ID, MV_BORROW);
		r = bi == BI_PARSE_INT ? type_opt(T_INT_ID) : bi == BI_PARSE_FLOAT ? type_opt(T_F64_ID) : T_STR_ID;
		break;
	}
	case BI_PRINT: case BI_PRINTLN: case BI_EPRINTLN: check_print_args(A, cn, print_ops); printing = 1; r = T_NOTHING_ID; break;
	case BI_FMT: check_print_args(A, cn, print_ops); printing = 1; r = T_STRING_ID; break;
	case BI_PANIC:
		if (cn == 0) error_at(NT(n), "panic needs a message");
		else { check_print_args(A, cn, print_ops); printing = 1; }
		r = T_NEVER_ID;
		break;
	case BI_ASSERT:
		if (cn < 1 || cn > 2) { error_at(NT(n), "assert(cond) or assert(cond, msg)"); break; }
		return check_assert(n, A, cn);
	case BI_CLONE: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId t = check_value(A[0], NONE, MV_BORROW);
		if (type_is_own(t)) error_at(NT(n), "cannot clone %s: it is own", type_str(t));
		else if ((types.v[t].flags & TF_HAS_MUT) && types.v[t].kind != TY_SLICE) error_at(NT(n), "cannot clone %s: it holds a *mut", type_str(t));
		r = t; if (types.v[t].kind == TY_STRING) r = T_STRING_ID;
		if (types.v[t].kind == TY_SLICE) r = type_array(types.v[t].a);   /* a copy of a view is an Array of its own */
		break;
	}
	case BI_FORGET: {
		if (!unsafe_here) error_at(NT(n), "forget ends a value without checks, write #unsafe forget(own x)");
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		check_value(A[0], NONE, MV_MOVE);
		break;
	}
	case BI_SOME: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId inner = exp != NONE && types.v[exp].kind == TY_OPT ? types.v[exp].a : NONE;
		TypeId t = check_value(A[0], inner, inner != NONE && type_is_own(inner) ? MV_MOVE : MV_MOVE);
		r = type_opt(inner != NONE ? inner : t);
		break;
	}
	case BI_OK: case BI_ERR: {
		if (exp == NONE || types.v[exp].kind != TY_RESULT) {
			error_at(NT(n), "cannot infer the Result type of %s(...), the context must give it", nm);
			for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
			r = T_BAD_ID; break;
		}
		TypeId want = bi == BI_OK ? types.v[exp].a : types.v[exp].b;
		if (bi == BI_OK && want == T_NOTHING_ID) { if (cn != 0) error_at(NT(n), "ok() takes no value for Result(Nothing, E)"); }
		else if (argc_is(n, 1, nm)) check_value(A[0], want, MV_MOVE);   /* as inner as its argument: set and return check the escape */
		r = exp;
		break;
	}
	case BI_REPLACE: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		if (!(NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT))) error_at(NT(A[0]), "replace takes the place as &mut place");
		TypeId pt = check_expr(A[0], NONE);
		TypeId t = types.v[pt].kind == TY_PTR ? types.v[pt].a : T_BAD_ID;
		check_value(A[1], t, MV_MOVE);
		if (NK(A[0]) == N_ADDR && place_outside(NA(A[0]))) check_fresh_store(A[1], t, store_dest(NA(A[0])), NT(A[1]));
		else if (NK(A[0]) == N_ADDR) taint_local(NA(A[0]), A[1], t);
		r = t; break;
	}
	case BI_TAKE: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		if (!(NK(A[0]) == N_ADDR && (NF(A[0]) & F_MUT))) error_at(NT(A[0]), "take takes the place as &mut place");
		TypeId pt = check_expr(A[0], NONE);
		TypeId t = types.v[pt].kind == TY_PTR ? types.v[pt].a : T_BAD_ID;
		if (types.v[t].kind != TY_OPT && types.v[t].kind != TY_BAD) error_at(NT(n), "take needs an optional place, not %s", type_str(t));
		r = t; break;
	}
	case BI_WITH_CAP: case BI_WITH_LEN: {
		TypeId cw = ctor_written; ctor_written = NONE;
		const char *cn_ = nm + 1;   /* the table says #with_cap */
		if (cw == NONE) {
			error_at(NT(n), "%s is a constructor: write Array(T).%s(n)", cn_, cn_);
			for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
			r = T_BAD_ID; break;
		}
		if (!argc_is(n, 1, cn_)) return set_type(n, T_BAD_ID);
		if (bi == BI_WITH_LEN && types.v[cw].kind == TY_ARRAY && type_is_own(types.v[cw].a)) error_at(NT(n), "with_len fills with zero values; own elements must be pushed");
		check_value(A[0], T_INT_ID, MV_BORROW);
		r = cw; break;
	}
	case BI_MEM_AT: case BI_MEM_ALLOC: case BI_MEM_ALLOC_ZEROED: case BI_MEM_WRITE: case BI_MEM_COPY: {
		if (!unsafe_here) { error_at(NT(n), "%s is unsafe, write #unsafe %s(...)", nm, nm); }
		if (bi == BI_MEM_AT) {
			/* the address of element i from p, in elements: *T gives *T, *mut T gives *mut T */
			if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
			TypeId pt = check_value(A[0], NONE, MV_BORROW);
			check_value(A[1], T_INT_ID, MV_BORROW);
			if (types.v[pt].kind == TY_PTR) { type_layout(types.v[pt].a, NT(n)); r = pt; }
			else { if (types.v[pt].kind != TY_BAD) error_at(NT(A[0]), "mem::at takes a pointer, not %s", type_str(pt)); r = T_BAD_ID; }
		} else if (bi == BI_MEM_ALLOC || bi == BI_MEM_ALLOC_ZEROED) {
			/* room for n values of T in the current arena: mem::alloc[T](n) */
			u32 rec = NB(n), na = extra.v[rec];
			if (!(NF(n) & F_TARGS) || extra.v[rec + 1 + na] != 1) {
				error_at(NT(n), "%s needs the type it makes room for: %s[T](n)", nm, nm);
				for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
				r = T_BAD_ID; break;
			}
			TypeId et = resolve_type(extra.v[rec + 2 + na]);
			if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
			check_value(A[0], T_INT_ID, MV_BORROW);
			if (types.v[et].kind == TY_BAD) { r = T_BAD_ID; break; }
			type_layout(et, NT(n));
			r = type_ptr(et, 1);
		} else if (bi == BI_MEM_WRITE) {
			/* x moves into the memory at p; what was there is neither read nor ended */
			if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
			TypeId pt = check_value(A[0], NONE, MV_BORROW);
			if (types.v[pt].kind != TY_PTR || !types.v[pt].b) {
				if (types.v[pt].kind != TY_BAD) error_at(NT(A[0]), "mem::write takes a *mut T, not %s", type_str(pt));
				check_expr(A[1], NONE);
				break;
			}
			TypeId et = types.v[pt].a;
			TypeId vt = check_value(A[1], et, type_is_own(et) ? MV_MOVE : MV_BORROW);
			check_launder(A[1], vt, NT(A[1]));
			check_escape(A[1], vt, 0, NT(A[1])); check_stack_escape(A[1], vt, NONE, NT(A[1]));
			if (NK(A[0]) == N_ADDR && !place_outside(NA(A[0]))) taint_local(NA(A[0]), A[1], vt);
			else check_fresh_store(A[1], vt, A[0], NT(A[1]));
		} else {
			/* n elements from src to dst, overlapping or not */
			if (!argc_is(n, 3, nm)) return set_type(n, T_BAD_ID);
			TypeId dt = check_value(A[0], NONE, MV_BORROW), st = check_value(A[1], NONE, MV_BORROW);
			check_value(A[2], T_INT_ID, MV_BORROW);
			if (types.v[dt].kind != TY_PTR || !types.v[dt].b) { if (types.v[dt].kind != TY_BAD) error_at(NT(A[0]), "mem::copy writes to a *mut T, not %s", type_str(dt)); break; }
			if (types.v[st].kind != TY_PTR) { if (types.v[st].kind != TY_BAD) error_at(NT(A[1]), "mem::copy reads from a *T, not %s", type_str(st)); break; }
			if (types.v[dt].a != types.v[st].a) { error_at(NT(n), "mem::copy between %s and %s: both sides must point to the same type", type_str(dt), type_str(st)); break; }
			if (type_is_own(types.v[dt].a)) error_at(NT(n), "mem::copy of own %s would duplicate them, move each with mem::move_out and mem::write", type_str_bare(types.v[dt].a));
			type_layout(types.v[dt].a, NT(n));
		}
		break;
	}
	case BI_MEM_IS_NULL: {
		/* p is the null pointer: no mark, nothing is read */
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId pt = check_value(A[0], NONE, MV_BORROW);
		if (types.v[pt].kind != TY_PTR && types.v[pt].kind != TY_BAD) error_at(NT(A[0]), "mem::is_null takes a pointer, not %s", type_str(pt));
		r = T_BOOL_ID;
		break;
	}
	case BI_BUILD_FLAG: {
		/* a constant; the name is a literal, so every flag the program asks for is known */
		if (!argc_is(n, 1, "build::flag")) return set_type(n, T_BAD_ID);
		check_value(A[0], T_STR_ID, MV_BORROW);
		if (NK(A[0]) != N_STR) error_at(NT(A[0]), "build::flag takes a string literal, the name given to --flag");
		else {
			StrId f = NA(A[0]);
			u32 k = 0;
			while (k < build_flags_asked.n && build_flags_asked.v[k] != f) k++;
			if (k == build_flags_asked.n) vpush(build_flags_asked, f);
		}
		r = T_BOOL_ID;
		break;
	}
	case BI_MEM_DEPTH_OF: {
		/* where p's memory lives: a read of its address, no mark */
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId pt = check_value(A[0], NONE, MV_BORROW);
		if (types.v[pt].kind != TY_PTR && types.v[pt].kind != TY_BAD) error_at(NT(A[0]), "mem::depth_of takes a pointer, not %s", type_str(pt));
		r = T_INT_ID;
		break;
	}
	case BI_MEM_USED: case BI_MEM_PEAK: case BI_MEM_ALLOCS: case BI_MEM_DEPTH: {
		/* the arena counters: no arguments, an int, no mark */
		if (!argc_is(n, 0, nm)) return set_type(n, T_BAD_ID);
		r = T_INT_ID;
		break;
	}
	case BI_MOVE_OUT: {
		/* the T at p, moved out bit for bit: a fresh owned value. p is left as it was. */
		if (!unsafe_here) error_at(NT(n), "mem::move_out moves a value out without checks, write #unsafe mem::move_out(p)");
		if (!argc_is(n, 1, "mem::move_out")) return set_type(n, T_BAD_ID);
		TypeId pt = check_value(A[0], NONE, MV_BORROW);
		if (types.v[pt].kind == TY_PTR && types.v[pt].b) r = types.v[pt].a;
		else { if (types.v[pt].kind != TY_BAD) error_at(NT(A[0]), "mem::move_out takes a *mut T, not %s", type_str(pt)); r = T_BAD_ID; }
		break;
	}
	case BI_WRAPPING_ADD: case BI_WRAPPING_SUB: case BI_WRAPPING_MUL: {
		/* arithmetic that wraps on purpose, in every build */
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		r = check_pair(A[0], NONE, A[1], exp, NT(n));
		if (!type_is_int(r) && types.v[r].kind != TY_BAD) error_at(NT(n), "%s needs integers, not %s", nm, type_str(r));
		break;
	}
	case BI_POPCOUNT: case BI_CTZ: case BI_CLZ: {
		/* bit counts of an integer, as an int; ctz and clz of 0 are its width */
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		TypeId t = check_value(A[0], NONE, MV_BORROW);
		if (!type_is_int(t) && types.v[t].kind != TY_BAD) error_at(NT(n), "%s needs an integer, not %s", nm, type_str(t));
		r = T_INT_ID;
		break;
	}
	case BI_MIN: case BI_MAX: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		r = check_pair(A[0], NONE, A[1], exp, NT(n));
		if (!type_is_num(r) && types.v[r].kind != TY_BAD) error_at(NT(n), "%s needs numbers", nm);
		break;
	}
	case BI_ABS: {
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		r = check_value(A[0], lit_target(exp), MV_BORROW);
		if (!type_is_num(r) && types.v[r].kind != TY_BAD) error_at(NT(n), "abs needs a number");
		break;
	}
	case BI_CLAMP: {
		if (!argc_is(n, 3, nm)) return set_type(n, T_BAD_ID);
		TypeId t = check_value(A[0], lit_target(exp), MV_BORROW);
		check_value(A[1], t, MV_BORROW); check_value(A[2], t, MV_BORROW);
		r = t;
		if (!type_is_num(r) && types.v[r].kind != TY_BAD) error_at(NT(n), "clamp needs numbers");
		break;
	}
	case BI_SQRT: case BI_SIN: case BI_COS: case BI_TAN: case BI_FLOOR: case BI_CEIL: case BI_ROUND: case BI_EXP: case BI_LOG:
	case BI_ASIN: case BI_ACOS: case BI_ATAN: case BI_LOG2:
		if (!argc_is(n, 1, nm)) return set_type(n, T_BAD_ID);
		r = float_arg(A[0], exp);
		break;
	case BI_ATAN2: case BI_POW: case BI_HYPOT: case BI_FMOD: {
		if (!argc_is(n, 2, nm)) return set_type(n, T_BAD_ID);
		/* an untyped argument takes the other one's type, as an operand does: pow(x, 0.5) */
		TypeId a, b;
		if (is_untyped(A[0]) && !is_untyped(A[1])) { b = float_arg(A[1], exp); a = float_arg(A[0], b); }
		else { a = float_arg(A[0], exp); b = float_arg(A[1], is_untyped(A[1]) && !is_untyped(A[0]) ? a : exp); }
		r = arith_unify(A[0], a, A[1], b, NT(n));
		break;
	}
	case BI_SORT: case BI_SORT_BY: {
		/* sort(&mut a) orders numbers and Str; sort_by(&mut a, { a, b => a < b }) orders by the block */
		int by = bi == BI_SORT_BY;
		if (!by && cn == 2 && NK(A[1]) == N_BLOCKEXPR) {
			error_at(NT(n), "sort takes one argument: a comparator goes to mut arr.sort_by({ a, b => ... })");
			check_expr(A[0], NONE); return set_type(n, T_BAD_ID);
		}
		if (!argc_is(n, by ? 2 : 1, nm)) return set_type(n, T_BAD_ID);
		TypeId c = check_container_arg(A[0], 1, nm);
		if (types.v[c].kind != TY_ARRAY && types.v[c].kind != TY_SLICE) { if (types.v[c].kind != TY_BAD) error_at(NT(n), "%s needs an Array or a Slice", nm); r = T_BAD_ID; break; }
		TypeId et = types.v[c].a;
		if (type_is_own(et)) error_at(NT(n), "%s of own elements is not supported", nm);
		if (!by) {
			/* a struct or enum sorts by its op_cmp, as a < b compares by it; gen finds the decl in sort_cmps */
			if (!type_is_num(et) && types.v[et].kind != TY_STR && types.v[et].kind != TY_BAD) {
				u32 d = op_overloadable(et) ? lookup_op("op_cmp", et) : NONE;
				int ok = 0;
				if (d != NONE) {
					Sig *s = &sigs.v[decls.v[d].aux];
					ok = s->np == 2 && s->ret == T_INT_ID && sparams.v[s->pstart].type == et && sparams.v[s->pstart + 1].type == et && !(decls.v[d].flags & (DF_INLINE | DF_GENERIC));
				}
				if (ok) { vpush(sort_cmps, n); vpush(sort_cmps, d); mark_fn_used(d); }
				else error_at(NT(n), "sort orders numbers, Str and types with an op_cmp, not %s: declare fn op_cmp(a: %s, b: %s) -> int, or mut arr.sort_by({ a, b => ... })", type_str(et), type_str(et), type_str(et));
			}
			break;
		}
		u32 blk = A[1];
		if (NK(blk) != N_BLOCKEXPR) { error_at(NT(blk), "sort_by takes a block: { a, b => a < b }"); check_expr(blk, NONE); break; }
		TypeId bt = type_new(TY_BLOCK, NONE);
		types.v[bt].fields = tfields.n; types.v[bt].count = 2;
		TField f1 = {intern_c("a"), et, 0, NT(blk), 0}, f2 = {intern_c("b"), et, 0, NT(blk), 0};
		vpush(tfields, f1); vpush(tfields, f2);
		types.v[bt].b = T_BOOL_ID; types.v[bt].flags |= TF_DONE;
		u32 rec = NA(blk);
		u32 bnp = extra.v[rec];
		if (bnp != 2) error_at(NT(blk), "the comparator takes two parameters: { a, b => ... }");
		u32 ptoks[2] = { bnp > 0 ? extra.v[rec + 1] : NT(blk), bnp > 1 ? extra.v[rec + 2] : NT(blk) };
		u32 drec = extra.n; vpush(extra, NONE); vpush(extra, NONE);
		block_src_flags = args_fresh_flags(A, 1);
		check_block_body(ptoks, 2, extra.v[rec + 1 + bnp], bt, 1, 0, 0, NT(blk), drec);
		node_aux[blk] = drec;
		set_type(blk, bt);
		break;
	}
	case BI_THREAD_SPAWN: {
		/* thread::spawn(f, arg): f is a *fn of one parameter, a name or any value; arg is checked as
		   the argument of a call through it, with its marks */
		if (!argc_is(n, 2, "spawn")) return set_type(n, T_BAD_ID);
		TypeId ft = check_value(A[0], NONE, MV_BORROW);
		Type *t = &types.v[ft];
		if (t->kind != TY_FNPTR || t->count != 1) {
			if (t->kind == TY_FNPTR) error_at(NT(A[0]), "spawn passes one argument, the function takes %u", t->count);
			else if (t->kind != TY_BAD) error_at(NT(A[0]), "spawn runs a *fn with one parameter, not %s", type_str(ft));
			check_expr(A[1], NONE); r = T_BAD_ID; break;
		}
		check_fnptr_arg(A[1], tfields.v[t->fields]);
		u32 k; for (k = 0; k < spawn_types.n && spawn_types.v[k] != ft; k++) {}
		if (k == spawn_types.n) vpush(spawn_types, ft);
		r = type_thread(t->b);
		break;
	}
	case BI_EACH: case BI_EACH_INDEXED: case BI_RANGE: case BI_SPLIT:
		error_at(NT(n), "%s is only for for loops: for x in %s(...)", nm, nm);
		for (u32 i = 0; i < cn; i++) check_expr(A[i], NONE);
		r = T_BAD_ID; break;
	default:
		error_at(NT(n), "%s cannot be called here", nm);
		r = T_BAD_ID;
	}
	call_args = local; call_nargs = cn;
	if (r == T_NEVER_ID) reach = 0;
	TypeId res = store_args(n, r);
	/* the op_fmt of each value follows the arguments in the record */
	if (printing) for (u32 i = 0; i < cn; i++) vpush(extra, print_ops[i]);
	call_args = argbuf.v;
	return res;
}

/* ---- joins ---- */
/* kill, kev: the narrowings this branch construct ended, per entry, kept while the next branch starts afresh */
typedef struct { Snap s; int has; const char *name; u32 nev0, nk; u32 *kill, *kev; } Acc;
static void acc_narrows(Acc *a) {
	if (a->nk < narrows.n) {
		a->kill = xrealloc(a->kill, narrows.n * sizeof *a->kill); a->kev = xrealloc(a->kev, narrows.n * sizeof *a->kev);
		for (u32 i = a->nk; i < narrows.n; i++) a->kill[i] = NONE;
		a->nk = narrows.n;
	}
	for (u32 i = 0; i < narrows.n; i++) {
		Narrow *w = &narrows.v[i];
		if (w->dead == NONE || w->dead_ev <= a->nev0) continue;
		if (a->kill[i] == NONE) { a->kill[i] = w->dead; a->kev[i] = w->dead_ev; }
		w->dead = NONE;
	}
}
static void acc_add(Acc *a, u32 limit, u32 tok, const char *name) {
	acc_narrows(a);
	if (!reach) return;
	if (!a->has) { a->s = snap_take(); a->has = 1; a->name = name; return; }
	for (u32 p = 0; p < limit && p < a->s.n; p++) if (snap_bit(&a->s, p) != bit(p)) {
		int ca = snap_bit(&a->s, p);
		error_at(tok, "%s consumed in %s but not in %s", path_name(p), ca ? a->name : name, ca ? name : a->name);
		break;
	}
}
static void acc_finish(Acc *a) {
	if (a->has) { snap_restore(a->s); reach = 1; snap_free(&a->s); }
	else reach = 0;
	/* a write on any branch ends the narrowing after the construct */
	for (u32 i = 0; i < a->nk && i < narrows.n; i++) if (a->kill[i] != NONE && narrows.v[i].dead == NONE) { narrows.v[i].dead = a->kill[i]; narrows.v[i].dead_ev = a->kev[i]; }
	free(a->kill); free(a->kev);
}

static int unify_compare;   /* the unifier serves a comparison: its message says so */
static TypeId unify_branches(u32 a, TypeId ta, u32 b, TypeId tb, u32 tok) {
	if (ta == tb) return ta;
	if (types.v[ta].kind == TY_NEVER) return tb;
	if (types.v[tb].kind == TY_NEVER) return ta;
	if (types.v[ta].kind == TY_BAD || types.v[tb].kind == TY_BAD) return T_BAD_ID;
	if (type_is_num(ta) && type_is_num(tb)) return arith_unify(a, ta, b, tb, tok);
	if (decay(ta) == decay(tb) && (ta != decay(ta) || tb != decay(tb))) {
		TypeId u = decay(ta);
		if (ta != u) coerce(a, ta, u, tok);
		if (tb != u) coerce(b, tb, u, tok);
		return u;
	}
	if (convertible(tb, ta)) { coerce(b, tb, ta, tok); return ta; }
	if (convertible(ta, tb)) { coerce(a, ta, tb, tok); return tb; }
	if (unify_compare) error_at(tok, "cannot compare %s with %s", type_str(ta), type_str(tb));
	else error_at(tok, "the branches have different types, %s and %s", type_str(ta), type_str(tb));
	return T_BAD_ID;
}

static int is_stmt_kind(u32 n) {
	switch (NK(n)) { case N_RETURN: case N_BREAK: case N_CONTINUE: case N_SET: case N_LET: case N_LOOP: case N_WHILE: case N_FOR: case N_ARENA: case N_IFLET: return 1; }
	return 0;
}

static TypeId check_branch(u32 b, TypeId exp, int as_value) {
	if (NK(b) == N_BLOCK) return as_value ? check_block_value(b, exp) : check_block(b);
	if (is_stmt_kind(b)) { check_stmt(b); return reach ? T_NOTHING_ID : T_NEVER_ID; }
	if (as_value) return check_value(b, exp, MV_MOVE);
	if (NK(b) == N_IF) { check_if(b, NONE, 0); node_cfl[b] |= 4096; return reach ? T_NOTHING_ID : T_NEVER_ID; }
	if (NK(b) == N_MATCH) { check_match(b, NONE, 0); node_cfl[b] |= 4096; return reach ? T_NOTHING_ID : T_NEVER_ID; }
	if (NK(b) == N_IFAS) { check_ifas(b); return reach ? T_NOTHING_ID : T_NEVER_ID; }
	TypeId t = check_expr(b, NONE);
	if (reach && type_is_own(t) && !is_place(b) && NK(b) != N_MARK && NK(b) != N_IF && NK(b) != N_MATCH) error_at(NT(b), "result not consumed");
	return reach ? T_NOTHING_ID : T_NEVER_ID;
}

/* a branch value that is an untyped constant, or an if/match all of whose branches are: it
   takes the type of a typed sibling branch (see check_if, check_match) */
static int is_untyped(u32 b) {
	switch (NK(b)) {
	case N_BLOCK: {
		if (NB(b) != 1) return 0;
		u32 s = extra.v[NA(b)];
		return NK(s) == N_EXPRSTMT && is_untyped(NA(s));
	}
	case N_IF: {
		u32 t = extra.v[NB(b)], e = extra.v[NB(b) + 1];
		return e != NONE && is_untyped(t) && is_untyped(e);
	}
	case N_IFAS: case N_IFLET: {
		u32 rec = NK(b) == N_IFAS ? NB(b) : NA(b);
		u32 t = extra.v[rec + 1], e = extra.v[rec + 2];
		return e != NONE && is_untyped(t) && is_untyped(e);
	}
	case N_MATCH: {
		u32 rec = NB(b), narms = extra.v[rec + 1];
		if (!narms) return 0;
		for (u32 i = 0; i < narms; i++) if (!is_untyped(NA(extra.v[rec + 2 + i]))) return 0;
		return 1;
	}
	}
	return is_lit(b);
}

/* an if-arm a build constant rules out: the nodes checking it makes are dead too */
static COLD TypeId check_dead_arm(u32 arm, TypeId exp, int as_value) {
	u32 lo = nodes.n;
	TypeId t = check_branch(arm, exp, as_value);
	if (nodes.n > lo) { vpush(dead_nodes, lo); vpush(dead_nodes, nodes.n); }
	return t;
}
#define check_arm(arm, dead, exp, as_value) ((arm) == (dead) ? check_dead_arm(arm, exp, as_value) : check_branch(arm, exp, as_value))

/* An if on a build constant: gen makes only the live arm, and the dead arm's parsed nodes reach no function.
   The parser makes a node after its children, cond then then then else, so they are one run. Returns the
   dead arm, or NONE. */
static COLD u32 fold_if(u32 n) {
	u32 c = NA(n), then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	int k = NK(c);
	if (!(k == N_QUAL || k == N_BOOL || (k == N_UN && NX(c) == T_NOT) || (k == N_BIN && (NX(c) == T_AND || NX(c) == T_OR)) ||
		(k == N_IDENT && node_ref[c] < decls.n && decls.v[node_ref[c]].kind == D_STATIC) || (k == N_CALL && node_ref[c] == BI_BUILD_FLAG && (node_cfl[c] & C_BUILTIN)))) return NONE;
	int fold = const_bool(cur_mod, c, 0);
	if (fold < 0) return NONE;
	node_cfl[n] |= fold ? C_IF_THEN : C_IF_ELSE;
	u32 dead = fold ? els : then;
	if (dead != NONE) { vpush(dead_nodes, fold ? then + 1 : NA(n) + 1); vpush(dead_nodes, dead + 1); }
	return dead;
}

static TypeId check_if(u32 n, TypeId exp, int as_value) {
	check_value(NA(n), T_BOOL_ID, MV_BORROW);
	u32 then = extra.v[NB(n)], els = extra.v[NB(n) + 1];
	u32 dead = have_build ? fold_if(n) : NONE;   /* on a build constant both arms are still checked */
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {.nev0 = narrow_ev};
	/* with no type asked for, an untyped constant branch is checked second and takes the
	   other branch's number type; if only the then-branch is untyped the order swaps */
	int free_ty = as_value && els != NONE && lit_target(exp) == NONE;
	int swap = free_ty && is_untyped(then) && !is_untyped(els);
	TypeId tt, te = T_NOTHING_ID;
	if (!swap) {
		tt = check_arm(then, dead, exp, as_value);
		acc_add(&acc, limit, NT(n), "the then-branch");
		snap_restore(s0); reach = r0;
		if (els != NONE) te = check_arm(els, dead, free_ty && is_untyped(els) && !is_untyped(then) && type_is_num(tt) ? tt : exp, as_value);
		else if (as_value) error_at(NT(n), "if used as a value needs an else");
		acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), els != NONE ? "the else-branch" : "the missing else");
	} else {
		te = check_arm(els, dead, exp, as_value);
		acc_add(&acc, limit, NT(els), "the else-branch");
		snap_restore(s0); reach = r0;
		tt = check_arm(then, dead, type_is_num(te) ? te : exp, as_value);
		acc_add(&acc, limit, NT(n), "the then-branch");
	}
	snap_free(&s0);
	acc_finish(&acc);
	if (!as_value) return set_type(n, reach ? T_NOTHING_ID : T_NEVER_ID);
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (types.v[tt].kind == TY_NEVER && types.v[te].kind == TY_NEVER) r = T_NEVER_ID;
	return set_type(n, r);
}

/* variant of an enum or member of an error set, by name */
static int variant_index(TypeId u, StrId name, TypeId *vt) {
	Type *t = &types.v[u];
	for (u32 i = 0; i < t->count; i++) if (tfields.v[t->fields + i].name == name) { *vt = tfields.v[t->fields + i].type; return (int)i; }
	return -1;
}
static u32 variant_tag(TypeId u, int idx) {
	if (types.v[u].kind == TY_ERRSET) return types.v[tfields.v[types.v[u].fields + idx].type].tag;
	return (u32)idx;
}

static TypeId scrutinee(u32 scrut, int own, TypeId *ut, int *via_ptr, int *ptr_mut, u32 tok) {
	TypeId t;
	u32 save = narrow_scrut;
	narrow_scrut = scrut;
	if (own) t = check_value(scrut, NONE, MV_RET);
	else t = check_expr(scrut, NONE);
	narrow_scrut = save;
	*via_ptr = 0; *ptr_mut = 0;
	TypeId u = t;
	if (types.v[u].kind == TY_PTR) { *via_ptr = 1; *ptr_mut = types.v[u].b; u = types.v[u].a; if (own) error_at(tok, "own needs a value, not a pointer"); }
	*ut = u;
	if (types.v[u].kind != TY_UNION && types.v[u].kind != TY_ERRSET && types.v[u].kind != TY_BAD) {
		error_at(tok, "%s is not an enum or an error set", type_str(u));
		*ut = T_BAD_ID;
	}
	if (!own && type_is_own(u) && !is_place(scrut) && !*via_ptr && reach) error_at(tok, "result not consumed: match it with if own ... as");
	return t;
}

/* `if mut p as`: the narrowed pointer is writable only with the mark */
static int mut_narrowing(u32 n, int via_ptr, int ptr_mut) {
	if (!(NF(n) & F_MUT)) return 0;
	if (!via_ptr) { error_at(NT(n), "nothing to mutate: mut narrows a *mut pointer"); return 0; }
	if (!ptr_mut) { error_at(NT(n), "the pointer is read-only, mut needs a *mut"); return 0; }
	return 1;
}

static TypeId check_match(u32 n, TypeId exp, int as_value) {
	u32 scrut = NA(n);
	u32 rec = NB(n);
	int own = (NF(n) & F_OWN) != 0;
	TypeId u; int via_ptr, ptr_mut;
	scrutinee(scrut, own, &u, &via_ptr, &ptr_mut, NT(n));
	ptr_mut = mut_narrowing(n, via_ptr, ptr_mut);
	TypeId save_hint = generic_hint; generic_hint = u;
	TypeId named = resolve_type_name(extra.v[rec], 0);
	generic_hint = save_hint;
	if (types.v[u].kind != TY_BAD && named != u && types.v[named].kind != TY_BAD) error_at(NT(extra.v[rec]), "the match names %s but the value is %s", type_str(named), type_str(u));
	if (types.v[u].kind == TY_BAD) u = named;
	if (types.v[u].kind != TY_UNION && types.v[u].kind != TY_ERRSET) { set_type(n, T_BAD_ID); return T_BAD_ID; }
	type_layout(u, NT(n));
	u32 narms = extra.v[rec + 1];
	u32 seen_mask_n = types.v[u].count;
	u8 *seen = xcalloc(seen_mask_n + 1);
	int has_else = 0;
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {.nev0 = narrow_ev};
	TypeId rt = NONE; u32 rt_node = NONE;
	/* untyped constant arms wait until the typed arms have set the type (see check_if) */
	u32 *deferred = xcalloc((narms + 1) * 4); u32 ndef = 0;
	for (u32 i = 0; i < narms; i++) {
		u32 arm = extra.v[rec + 2 + i];
		snap_restore(s0); reach = r0;
		TypeId vt = NONE; int idx = -1;
		if (NX(arm)) { if (has_else) error_at(NT(arm), "else given twice"); has_else = 1; node_aux[arm] = NONE; }
		else {
			idx = variant_index(u, TOKSTR(NT(arm)), &vt);
			if (idx < 0) error_at(NT(arm), "%s has no variant %s", type_str(u), str_of(TOKSTR(NT(arm))));
			else { if (seen[idx]) error_at(NT(arm), "%s handled twice", str_of(TOKSTR(NT(arm)))); seen[idx] = 1; node_aux[arm] = variant_tag(u, idx); node_type[arm] = vt; }
		}
		scope_push();
		u32 nmark = narrows.n;
		if (vt != NONE) {
			if (own) {
				if (NK(scrut) == N_IDENT) {
					u32 d = declare_local(D_LOCAL, NA(scrut), vt, NT(arm), DF_MUT);
					bind_fresh(d, scrut);
					node_ref[arm] = d;
				} else node_ref[arm] = NONE;
			} else if (is_place(scrut) || via_ptr) {
				Narrow w = {scrut, vt, types.v[u].payload_off, via_ptr, ptr_mut, u, NONE, 0, NONE, 0};
				if (is_place(scrut)) vpush(narrows, w);
			}
		}
		int defer = as_value && lit_target(exp) == NONE && is_untyped(NA(arm));
		TypeId bt = defer ? NONE : check_branch(NA(arm), exp, as_value);
		if (defer) deferred[ndef++] = arm;
		else if (as_value) {
			if (rt == NONE || types.v[rt].kind == TY_NEVER) { rt = bt; rt_node = NA(arm); }
			else if (exp == NONE) rt = unify_branches(rt_node, rt, NA(arm), bt, NT(arm));
		}
		narrows.n = nmark;
		scope_pop(NT(arm));
		acc_add(&acc, limit, NT(arm), NX(arm) ? "the else arm" : str_of(TOKSTR(NT(arm))));
	}
	if (!has_else) for (u32 i = 0; i < types.v[u].count; i++) if (!seen[i]) { error_at(NT(n), "%s.%s not handled", type_str(u), str_of(tfields.v[types.v[u].fields + i].name)); break; }
	free(seen);
	snap_free(&s0);
	acc_finish(&acc);
	for (u32 i = 0; i < ndef; i++) {
		u32 arm = deferred[i];
		TypeId bt = check_branch(NA(arm), rt != NONE && type_is_num(rt) ? rt : exp, as_value);
		if (rt == NONE || types.v[rt].kind == TY_NEVER) { rt = bt; rt_node = NA(arm); }
		else if (exp == NONE) rt = unify_branches(rt_node, rt, NA(arm), bt, NT(arm));
	}
	free(deferred);
	if (!as_value) return set_type(n, reach ? T_NOTHING_ID : T_NEVER_ID);
	if (exp != NONE) rt = exp;
	return set_type(n, rt == NONE ? T_BAD_ID : rt);
}

static void check_ifas(u32 n) { check_ifas_v(n, NONE, 0); }
/* as_value: if x as V then a else b used as a value; the rules of the if expression */
static TypeId check_ifas_v(u32 n, TypeId exp, int as_value) {
	u32 scrut = NA(n);
	u32 rec = NB(n);
	int own = (NF(n) & F_OWN) != 0;
	TypeId u; int via_ptr, ptr_mut;
	scrutinee(scrut, own, &u, &via_ptr, &ptr_mut, NT(n));
	ptr_mut = mut_narrowing(n, via_ptr, ptr_mut);
	u32 tn = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2];
	TypeId save_hint = generic_hint; generic_hint = u;
	TypeId vt = resolve_type_name(tn, 1);
	generic_hint = save_hint;
	int idx = -1;
	if (types.v[u].kind == TY_UNION) {
		if ((types.v[vt].flags & TF_VARIANT) && types.v[vt].a == u) idx = (int)types.v[vt].b;
		else if (types.v[vt].kind != TY_BAD) error_at(NT(tn), "%s is not a variant of %s", type_str(vt), type_str(u));
	} else if (types.v[u].kind == TY_ERRSET) {
		TypeId x;
		idx = (types.v[vt].flags & TF_ERROR) ? variant_index(u, types.v[vt].name, &x) : -1;
		if (idx < 0 && types.v[vt].kind != TY_BAD) error_at(NT(tn), "%s is not in %s", type_str(vt), type_str(u));
	}
	if (idx >= 0) { node_aux[n] = variant_tag(u, idx); type_layout(u, NT(n)); }
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {.nev0 = narrow_ev};
	scope_push();
	u32 nmark = narrows.n;
	node_ref[n] = NONE;
	if (idx >= 0) {
		if (own) {
			if (NK(scrut) == N_IDENT) { node_ref[n] = declare_local(D_LOCAL, NA(scrut), vt, NT(n), DF_MUT); bind_fresh(node_ref[n], scrut); }
		} else if (is_place(scrut)) {
			Narrow w = {scrut, vt, types.v[u].payload_off, via_ptr, ptr_mut, u, NONE, 0, NONE, 0};
			vpush(narrows, w);
		}
	}
	node_type[n] = vt;   /* the variant, for the statement form; the value form stores its result below */
	if (extra.v[rec + 3] != NONE) check_value(extra.v[rec + 3], T_BOOL_ID, MV_BORROW);   /* the guard, with s narrowed */
	TypeId tt = check_branch(then, exp, as_value), te = T_NOTHING_ID;
	narrows.n = nmark;
	scope_pop(NT(then));
	acc_add(&acc, limit, NT(n), "the matching branch");
	snap_restore(s0); reach = r0;
	if (own && els == NONE) error_at(NT(n), "if own x as V needs an else that consumes the other variants");
	else if (as_value && els == NONE) error_at(NT(n), "if used as a value needs an else");
	if (els != NONE) {
		if (own && NK(scrut) == N_IDENT) {
			/* the rest is still the whole value */
			scope_push();
			u32 d = declare_local(D_LOCAL, NA(scrut), u, NT(els), DF_MUT);
			bind_fresh(d, scrut);
			node_aux[els] = d;
			te = check_branch(els, exp, as_value);
			scope_pop(NT(els));
		} else te = check_branch(els, exp, as_value);
	}
	acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), "the else-branch");
	snap_free(&s0);
	acc_finish(&acc);
	if (!as_value) return reach ? T_NOTHING_ID : T_NEVER_ID;
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (types.v[tt].kind == TY_NEVER && types.v[te].kind == TY_NEVER) r = T_NEVER_ID;
	return set_type(n, r);
}

static void check_iflet(u32 n) { check_iflet_v(n, NONE, 0); }
/* as_value: if let x = v then a else b used as a value; the rules of the if expression */
static TypeId check_iflet_v(u32 n, TypeId exp, int as_value) {
	u32 rec = NA(n);
	u32 val = extra.v[rec], then = extra.v[rec + 1], els = extra.v[rec + 2], ebind = extra.v[rec + 3];
	int own = (NF(n) & F_OWN) != 0;
	TypeId t = own ? check_value(val, NONE, MV_RET) : check_expr(val, NONE);
	int consumed = own || (type_is_own(t) && !is_place(val));
	TypeId T = T_BAD_ID, E = NONE;
	int via_ptr = types.v[t].kind == TY_PTR && types.v[types.v[t].a].kind == TY_OPT;
	if (via_ptr) {
		/* through a pointer to an optional the binding points at the payload: *mut T when written `mut` */
		int pmut = types.v[t].b != 0, bmut = (NF(n) & F_MUT) != 0;
		if (own) error_at(NT(val), "own does not apply to a pointer: if let through %s borrows", type_str(t));
		if (bmut && !pmut) error_at(NT(n), "mut needs a *mut ?T: %s is read-only", type_str(t));
		T = type_ptr(types.v[types.v[t].a].a, bmut && pmut);
	}
	else if (types.v[t].kind == TY_OPT) T = types.v[t].a;
	else if (types.v[t].kind == TY_RESULT) { T = types.v[t].a; E = types.v[t].b; }
	else if (types.v[t].kind == TY_PTR && types.v[types.v[t].a].kind == TY_RESULT) error_at(NT(val), "if let through a pointer needs an optional, not %s", type_str(t));
	else if (types.v[t].kind != TY_BAD) error_at(NT(val), "if let needs an optional or a Result, not %s", type_str(t));
	u32 limit = paths.n;
	Snap s0 = snap_take(); int r0 = reach;
	Acc acc = {.nev0 = narrow_ev};
	scope_push();
	/* like let: read-only unless written `if let mut x` or handed over with own */
	int fl = consumed ? DF_MUT : (NF(n) & F_MUT) ? (DF_MUT | (type_is_own(T) ? DF_BORROW : 0)) : (DF_RO | (type_is_own(T) ? DF_BORROW : 0));
	node_ref[n] = declare_local(D_LOCAL, TOKSTR(NT(n)), T, NT(n), fl);
	bind_fresh(node_ref[n], val);
	if (via_ptr && stack_addr(val)) decls.v[node_ref[n]].flags |= DF_STACKPTR;   /* the payload is as much on the stack as the subject */
	if (stack_view(val) && (types.v[T].flags & TF_HOLDS_MEM)) decls.v[node_ref[n]].flags |= DF_STACKVIEW;
	u32 guard = extra.v[rec + 4];
	if (guard != NONE) {   /* if let v = o and v > 1: a false guard must not drop an own value */
		if (consumed && (type_is_own(T) || (E != NONE && type_is_own(E)))) error_at(NT(guard), "an own value cannot be guarded: a false guard would drop it; nest the if");
		check_value(guard, T_BOOL_ID, MV_BORROW);
	}
	TypeId tt = check_branch(then, exp, as_value), te = T_NOTHING_ID;
	scope_pop(NT(then));
	acc_add(&acc, limit, NT(n), "the then-branch");
	snap_restore(s0); reach = r0;
	if (as_value && els == NONE) error_at(NT(n), "if used as a value needs an else");
	node_aux[n] = NONE;
	scope_push();
	if (ebind != NONE) {
		if (E == NONE && types.v[t].kind == TY_BAD) node_aux[n] = declare_local(D_LOCAL, TOKSTR(ebind), T_BAD_ID, ebind, DF_RO);   /* the subject failed already */
		else if (E == NONE) error_at(ebind, "none has nothing to bind");
		else { node_aux[n] = declare_local(D_LOCAL, TOKSTR(ebind), E, ebind, consumed ? DF_MUT : (DF_RO | (type_is_own(E) ? DF_BORROW : 0))); bind_fresh(node_aux[n], val); }
	} else if (E != NONE && consumed && type_is_own(E)) error_at(NT(n), "the error is own and not consumed, bind it: else e { ... }");
	if (els != NONE) te = check_branch(els, exp, as_value);
	scope_pop(els != NONE ? NT(els) : NT(n));
	acc_add(&acc, limit, els != NONE ? NT(els) : NT(n), "the else-branch");
	snap_free(&s0);
	acc_finish(&acc);
	if (!as_value) return reach ? T_NOTHING_ID : T_NEVER_ID;
	TypeId r = exp != NONE ? exp : unify_branches(then, tt, els, te, NT(n));
	if (types.v[tt].kind == TY_NEVER && types.v[te].kind == TY_NEVER) r = T_NEVER_ID;
	return set_type(n, r);
}

/* x orelse ... where x is neither an optional nor a Result; m[k] on a Map is named the read that may miss */
static COLD void orelse_misuse(u32 n, TypeId lt, u32 kind, u32 rhs) {
	u32 l = NA(n);
	TypeId bt = NK(l) == N_INDEX ? node_type[NA(l)] : NONE;
	if (bt != NONE && types.v[bt].kind == TY_PTR) bt = types.v[bt].a;
	if (bt != NONE && types.v[bt].kind == TY_MAP) {
		const char *fb = kind == ORELSE_EXPR && !is_stmt_kind(rhs) ? node_str(rhs, 1, "...") : "...";
		error_at(NT(l), "%s panics when the key is missing, so it takes no orelse: get(%s, %s) orelse %s is the read that may miss",
			node_str(l, 0, "m[k]"), arg_text(NA(l)), node_str(NB(l), 0, "k"), fb);
	} else error_at(NT(n), "orelse needs an optional or a Result, not %s", type_str(lt));
}

static TypeId check_orelse(u32 n, TypeId exp) {
	u32 rec = NB(n);
	u32 kind = extra.v[rec], bind = extra.v[rec + 1], rhs = extra.v[rec + 2];
	TypeId lt = check_value(NA(n), NONE, MV_MOVE);
	TypeId T = T_BAD_ID, E = NONE;
	if (types.v[lt].kind == TY_OPT) T = types.v[lt].a;
	else if (types.v[lt].kind == TY_RESULT) { T = types.v[lt].a; E = types.v[lt].b; }
	else if (types.v[lt].kind != TY_BAD) orelse_misuse(n, lt, kind, rhs);
	(void)exp;
	u32 limit = paths.n;
	Acc acc = {.nev0 = narrow_ev};
	acc_add(&acc, limit, NT(n), "the value path");
	node_aux[n] = NONE;
	if (kind == ORELSE_EXPR) {
		if (is_stmt_kind(rhs)) check_stmt(rhs);
		else check_value(rhs, T, MV_MOVE);
		if (E != NONE && type_is_own(E)) error_at(NT(n), "e not consumed, bind it: orelse e { ... }");
	} else {
		scope_push();
		if (bind != NONE) {
			if (E == NONE && types.v[T].kind == TY_BAD) node_aux[n] = declare_local(D_LOCAL, TOKSTR(bind), T_BAD_ID, bind, DF_RO);   /* the subject failed already */
			else if (E == NONE) error_at(bind, "none has nothing to bind");
			else { node_aux[n] = declare_local(D_LOCAL, TOKSTR(bind), E, bind, type_is_own(E) ? DF_MUT : DF_RO); bind_fresh(node_aux[n], NA(n)); }
		} else if (E != NONE && type_is_own(E)) error_at(NT(n), "e not consumed, bind it: orelse e { ... }");
		check_block_value(rhs, T);
		scope_pop(NT(rhs));
	}
	acc_add(&acc, limit, NT(rhs), "the orelse branch");
	acc_finish(&acc);
	return set_type(n, T);
}

/* [N]T(fill = x) and [N]T[a, b, c], and a plain [a, b, c] where a [N]T is expected */
static TypeId check_fixedlit(u32 n) {
	TypeId t = resolve_type(NA(n));
	u32 rec = NB(n), kind = extra.v[rec], cnt = extra.v[rec + 1];
	TypeId et = types.v[t].kind == TY_FIXED ? types.v[t].a : NONE;
	if (kind == 0) { check_value(extra.v[rec + 2], et, MV_MOVE); }
	else {
		if (et != NONE && cnt != types.v[t].b) error_at(NT(n), "%s needs exactly %u elements, got %u", type_str(t), types.v[t].b, cnt);
		for (u32 i = 0; i < cnt; i++) check_value(extra.v[rec + 2 + i], et, MV_MOVE);
	}
	node_aux[n] = 0;
	return set_type(n, t);
}

static TypeId check_arraylit(u32 n, TypeId exp) {
	if (exp != NONE && types.v[exp].kind == TY_FIXED) {
		TypeId fe = types.v[exp].a;
		if (NB(n) != types.v[exp].b) error_at(NT(n), "%s needs exactly %u elements, got %u", type_str(exp), types.v[exp].b, NB(n));
		for (u32 i = 0; i < NB(n); i++) check_value(extra.v[NA(n) + i], fe, MV_MOVE);
		return set_type(n, exp);
	}
	/* the element type the context asks for: Array(T), Slice(T), *[T], *mut [T] */
	TypeId et = NONE, ex = exp != NONE && types.v[exp].kind == TY_PTR ? types.v[exp].a : exp;
	if (ex != NONE && (types.v[ex].kind == TY_ARRAY || types.v[ex].kind == TY_SLICE) && types.v[types.v[ex].a].kind != TY_TPARAM) et = types.v[ex].a;
	/* else the first typed element decides it, and untyped constants take it: [-1.0, t, 0.0] */
	int ctx = et != NONE;
	for (int pass = 0; pass < 2; pass++)
		for (u32 i = 0; i < NB(n); i++) {
			u32 e = extra.v[NA(n) + i];
			if ((!ctx && is_untyped(e)) != pass) continue;
			if (et == NONE) { TypeId t0 = check_value(e, NONE, MV_MOVE); et = decay(t0); if (et != t0) coerce(e, t0, et, NT(e)); }
			else check_value(e, et, MV_MOVE);
		}
	if (et == NONE) { error_at(NT(n), "cannot infer the element type of []"); return set_type(n, T_BAD_ID); }
	if (types.v[et].kind == TY_NONE_LIT) error_at(NT(n), "cannot infer the element type");
	return set_type(n, type_array(et));
}

static TypeId check_anonlit(u32 n, TypeId exp) {
	u32 na = NB(n);
	TypeId t = NONE;
	if (exp != NONE && types.v[exp].kind == TY_STRUCT && types.v[exp].name == NONE) t = exp;
	u32 rec;
	if (t == NONE) {
		t = type_new(TY_STRUCT, NONE);
		types.v[t].fields = tfields.n; types.v[t].count = na;
		for (u32 i = 0; i < na; i++) { u32 a = extra.v[NA(n) + i]; TField f = {NK(a) == N_NAMED ? TOKSTR(NT(a)) : NONE, T_BAD_ID, 0, NT(a), 0}; vpush(tfields, f); }
		for (u32 i = 0; i < na; i++) {
			u32 a = extra.v[NA(n) + i];
			if (NK(a) != N_NAMED) { error_at(NT(a), "struct literals name every field"); continue; }
			TypeId fty = check_value(NA(a), NONE, MV_MOVE);   /* may grow tfields: store after */
			tfields.v[types.v[t].fields + i].type = fty;
		}
		/* intern by shape */
		for (TypeId o = T_FIXED_COUNT; o < t; o++) {
			Type *a = &types.v[o], *b = &types.v[t];
			if (a->kind != TY_STRUCT || a->name != NONE || a->count != b->count || (a->flags & TF_VARIANT)) continue;
			int same = 1;
			for (u32 i = 0; i < a->count && same; i++)
				same = tfields.v[a->fields + i].name == tfields.v[b->fields + i].name && tfields.v[a->fields + i].type == tfields.v[b->fields + i].type;
			if (same) { types.n--; tfields.n -= na; t = o; break; }
		}
		type_layout(t, NT(n));
		rec = extra.n;   /* after the field values: checking a call adds to extra */
		for (u32 i = 0; i < na; i++) vpush(extra, NA(extra.v[NA(n) + i]));
	} else {
		u32 nf = types.v[t].count;
		u32 res_small[64], *res = nf <= 64 ? res_small : xrealloc(NULL, nf * sizeof *res);
		for (u32 i = 0; i < nf; i++) res[i] = NONE;
		for (u32 i = 0; i < na; i++) {
			u32 a = extra.v[NA(n) + i];
			int idx = -1;
			if (NK(a) == N_NAMED) tfield_type(t, TOKSTR(NT(a)), NULL, &idx);
			if (idx < 0) { error_at(NT(a), "%s has no field %s", type_str(t), NK(a) == N_NAMED ? str_of(TOKSTR(NT(a))) : "?"); continue; }
			res[idx] = NA(a);
			check_value(NA(a), tfields.v[types.v[t].fields + idx].type, MV_MOVE);
		}
		rec = extra.n;
		for (u32 i = 0; i < nf; i++) { if (res[i] == NONE) error_at(NT(n), "missing field %s", str_of(tfields.v[types.v[t].fields + i].name)); vpush(extra, res[i]); }
		if (res != res_small) free(res);
	}
	node_aux[n] = rec;
	return set_type(n, t);
}

static TypeId check_cast(u32 n) {
	TypeId to = resolve_type(NA(n));
	TypeId from = check_value(NB(n), NONE, MV_BORROW);
	Type *f = &types.v[from], *t = &types.v[to];
	if (f->kind == TY_BAD || t->kind == TY_BAD) return set_type(n, to);
	if (NX(n) == 2) { /* u8(x): numbers only, checked when it narrows */
		if (type_is_int(to) && (type_payloadless(from) || ((f->flags & TF_VARIANT) && f->kind == TY_STRUCT && f->count == 0 && type_payloadless(f->a)))) return set_type(n, to);   /* int(c): the tag, 0 for the first variant */
		if (!type_is_num(from) && f->kind != TY_BOOL) error_at(NT(n), "%s(x) converts numbers, not %s; use #cast for other conversions", type_str(to), type_str(from));
		return set_type(n, to);
	}
	if (NX(n)) { /* #bitcast */
		if (!type_is_scalar(from) || !type_is_scalar(to) || f->size != t->size) error_at(NT(n), "#bitcast between sizes %u and %u", f->size, t->size);
		return set_type(n, to);
	}
	int ok = 0;
	if ((type_is_num(from) || f->kind == TY_BOOL) && type_is_num(to)) ok = 1;
	if (f->kind == TY_PTR && t->kind == TY_PTR) ok = 1;
	if (f->kind == TY_PTR && type_is_int(to) && type_bits(to) == 64) ok = 1;
	if (type_is_int(from) && t->kind == TY_PTR) ok = 1;
	if (type_is_int(from) && t->kind == TY_BOOL) ok = 1;
	if (type_payloadless(from) && type_is_int(to)) ok = 1;
	if (!ok) error_at(NT(n), "#cast cannot turn %s into %s", type_str(from), type_str(to));
	return set_type(n, to);
}

/* An operator on a struct, enum, Str or Handle calls a function of the left operand's type, found like
   index is (functions chapter, 3a): a + b is op_add(a, b), a == b is op_eq(a, b), a != b is not op_eq(a, b),
   and the four orderings compare op_cmp(a, b) with 0. The left operand decides. */
static const char *op_fn_name(int op) {
	switch (op) {
	case T_PLUS: return "op_add";
	case T_MINUS: return "op_sub";
	case T_STAR: return "op_mul";
	case T_SLASH: return "op_div";
	case T_PERCENT: return "op_rem";
	case T_EQEQ: case T_NE: return "op_eq";
	case T_LT: case T_LE: case T_GT: case T_GE: return "op_cmp";
	}
	return NULL;
}
static int op_overloadable(TypeId t) {
	int k = types.v[t].kind;
	return k == TY_STRUCT || k == TY_UNION || k == TY_STR || k == TY_STRING || k == TY_HANDLE;
}
/* the function for `a op b` on ta, or NONE */
static u32 lookup_op(const char *fn, TypeId ta) { return lookup_fn_overload(intern_c(fn), ta); }
/* rewrites node n, `a op b` with a of a type that has the op_ function, into the call, and checks it */
static TypeId bin_by_call(u32 n, const char *fn, TypeId exp) {
	int op = NX(n);
	u32 a = NA(n), b = NB(n), tok = NT(n);
	u32 rec = extra.n;
	vpush(extra, 1); vpush(extra, b);
	if (op == T_NE) {
		u32 call = mk_node(N_DOTCALL, 0, 0, synth_tok(tok, fn), a, rec);
		node_cfl[call] |= C_USERIDX;
		NK(n) = N_UN; NX(n) = T_NOT; NA(n) = call; NB(n) = 0;
	} else if (op == T_LT || op == T_LE || op == T_GT || op == T_GE) {
		u32 call = mk_node(N_DOTCALL, 0, 0, synth_tok(tok, fn), a, rec);
		node_cfl[call] |= C_USERIDX;
		vpush(nums, 0);
		u32 zero = mk_node(N_INT, 0, 0, tok, nums.n - 1, 0);
		NA(n) = call; NB(n) = zero;   /* op_cmp(a, b) < 0 and so on */
	} else {
		NK(n) = N_DOTCALL; NT(n) = synth_tok(tok, fn); NA(n) = a; NB(n) = rec;
		node_cfl[n] |= C_USERIDX;
	}
	return check_expr(n, exp);
}

static TypeId check_bin(u32 n, TypeId exp) {
	int op = NX(n);
	u32 a = NA(n), b = NB(n);
	switch (op) {
	case T_AND: case T_OR:
		check_value(a, T_BOOL_ID, MV_BORROW);
		check_value(b, T_BOOL_ID, MV_BORROW);
		return set_type(n, T_BOOL_ID);
	case T_DOTDOT: case T_DOTDOTEQ:
		error_at(NT(n), "a range is only valid in for: for i in a..b");
		check_expr(a, NONE); check_expr(b, NONE);
		return set_type(n, T_BAD_ID);
	case T_EQEQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE: {
		TypeId ta, tb;
		if (is_lit(a) && !is_lit(b)) { tb = check_operand(b, NONE); ta = check_operand(a, type_is_num(tb) ? tb : NONE); }
		else {
			ta = check_operand(a, NONE);
			if (op_overloadable(ta)) {
				const char *fn = op_fn_name(op);
				if (lookup_op(fn, ta) != NONE) return bin_by_call(n, fn, exp);
			}
			tb = check_operand(b, type_is_num(ta) ? ta : NONE);
		}
		int none_cmp = (types.v[ta].kind == TY_NONE_LIT && types.v[tb].kind == TY_OPT) ||
			(types.v[tb].kind == TY_NONE_LIT && types.v[ta].kind == TY_OPT);
		TypeId t;
		if (type_is_num(ta) && type_is_num(tb)) t = arith_unify(a, ta, b, tb, NT(n));
		else { unify_compare = 1; t = unify_branches(a, ta, b, tb, NT(n)); unify_compare = 0; }
		Type *ty = &types.v[t];
		int eq = op == T_EQEQ || op == T_NE;
		if (ty->kind == TY_BAD) {}
		else if (type_is_num(t)) {}
		else if (eq && none_cmp) {}
		else if (ty->kind == TY_STR) {}
		else if (eq && (ty->kind == TY_BOOL || ty->kind == TY_PTR || ty->kind == TY_FNPTR || type_payloadless(t))) {}
		else if (eq && ty->kind == TY_UNION) error_at(NT(n), "%s has payloads, so no %s: test the variant with if x as %s.Name, or write op_eq", type_str(t), tok_name(op), type_str(t));
		else if (op_overloadable(t)) error_at(NT(n), "%s has no %s, write %s", type_str(t), tok_name(op), op_fn_name(op));
		else error_at(NT(n), "%s cannot be compared with %s", type_str(t), tok_name(op));
		return set_type(n, T_BOOL_ID);
	}
	case T_SHL: case T_SHR: {
		/* the left operand decides the type; the count is any integer */
		TypeId t = check_value(a, lit_target(exp), MV_BORROW);
		TypeId ct = check_value(b, NONE, MV_BORROW);
		if (!type_is_int(t) && types.v[t].kind != TY_BAD) error_at(NT(n), "%s needs integers, not %s", tok_name(op), type_str(t));
		if (!type_is_int(ct) && types.v[ct].kind != TY_BAD) error_at(NT(b), "a shift count must be an integer");
		return set_type(n, t);
	}
	default: {
		int bitwise = op == T_AMP || op == T_PIPE || op == T_CARET || op == T_SHL || op == T_SHR;
		TypeId ta = NONE;
		if (!is_untyped(a)) {
			ta = check_operand(a, lit_target(exp));
			if (op_overloadable(ta)) {
				const char *fn = op_fn_name(op);
				if (fn && lookup_op(fn, ta) != NONE) return bin_by_call(n, fn, exp);
				if (fn && op == T_PLUS && (types.v[ta].kind == TY_STR || types.v[ta].kind == TY_STRING)) error_at(NT(n), "%s has no +: fmt(a, b) joins into a String, mut s.push_str(b) appends", type_str(ta));
				else if (fn) error_at(NT(n), "%s has no %s, write %s", type_str(ta), tok_name(op), fn);
				if (fn) { check_expr(b, NONE); return set_type(n, T_BAD_ID); }
			}
		}
		TypeId t = check_pair(a, ta, b, exp, NT(n));
		if (types.v[t].kind == TY_BAD) return set_type(n, t);
		if (bitwise && !type_is_int(t)) error_at(NT(n), "%s needs integers, not %s", tok_name(op), type_str(t));
		else if (!bitwise && !type_is_num(t)) error_at(NT(n), "%s needs numbers, not %s", tok_name(op), type_str(t));
		if (op == T_PERCENT && type_is_float(t)) error_at(NT(n), "%% needs integers, use fmod");
		return set_type(n, t);
	}
	}
}

static TypeId check_expr(u32 n, TypeId exp) {
	sema_tables_grow();
	int k = NK(n);
	if (k != N_FIELDX && k != N_INDEX && k != N_DEREF) write_ctx = 0;
	if ((node_cfl[n] & 4096) && (k == N_CALL || k == N_DOTCALL || k == N_ARRAYLIT || k == N_FIXEDLIT || k == N_ANONLIT ||
		k == N_IF || k == N_MATCH || k == N_ORELSE || k == N_CAST || k == N_UNSAFE || k == N_BIN))
		return node_type[n];
	int sup = suppress_use;
	if (k != N_IDENT && k != N_FIELDX && k != N_INDEX && k != N_DEREF) suppress_use = 0;
	TypeId t = T_BAD_ID;
	switch (k) {
	case N_INT: t = check_int_lit(n, exp, 0); break;
	case N_FLOAT: {
		TypeId lt = lit_target(exp);
		t = set_type(n, lt != NONE && type_is_float(lt) ? lt : T_F64_ID);
		double d; memcpy(&d, &nums.v[NA(n)], 8);
		if (!float_fits(d, t)) { char b[32]; snprintf(b, sizeof b, "%g", d); error_at(NT(n), "%s does not fit %s", b, type_str(t)); }
		break;
	}
	case N_CHAR: t = set_type(n, T_U8_ID); break;
	case N_STR: case N_EMBED: t = set_type(n, T_STR_ID); break;
	case N_BOOL: t = set_type(n, T_BOOL_ID); break;
	case N_IDENT: t = check_ident(n, exp); break;
	case N_QUAL: {
		u32 m = lookup_import(cur_mod, NA(n), NT(n));
		if (m == NONE) { t = set_type(n, T_BAD_ID); break; }
		int d = module_lookup(m, NB(n));
		if (d >= 0 && (decls.v[d].kind == D_FN || decls.v[d].kind == D_EXTERN)) { visible((u32)d, NT(n)); t = fn_value(n, (u32)d); break; }
		if (d < 0 || decls.v[d].kind != D_STATIC) { error_at(NT(n), "%s has no global %s", str_of(NA(n)), str_of(NB(n))); t = set_type(n, T_BAD_ID); break; }
		visible((u32)d, NT(n));
		t = static_use(n, (u32)d, exp);
		break;
	}
	case N_FIELDX: t = check_field(n); break;
	case N_INDEX: t = check_index(n); break;
	case N_DEREF: {
		TypeId pt = check_expr(NA(n), NONE);
		if (types.v[pt].kind != TY_PTR) { if (types.v[pt].kind != TY_BAD) error_at(NT(n), "%s is not a pointer", type_str(pt)); t = set_type(n, T_BAD_ID); break; }
		t = types.v[pt].a;
		if (!types.v[pt].b || (node_cfl[NA(n)] & C_RO)) { node_cfl[n] |= C_RO; t = type_strip_mut(t); }
		t = set_type(n, t);
		if (node_cfl[n] & C_USERIDX) { narrow_lookup(n); t = node_type[n]; }
		break;
	}
	case N_ADDR: {
		u32 in = NA(n);
		int m = (NF(n) & F_MUT) != 0, marked = (NF(n) & F_UNSAFEFN) != 0;
		write_ctx = m;
		int gsave = global_ok;
		global_ok = marked || gsave;
		TypeId it = check_expr(in, NK(in) == N_ARRAYLIT ? exp : NONE);   /* &[1.0, 2.0] for a *[f32] */
		global_ok = gsave;
		write_ctx = 0;
		/* index_mut's own receiver is not a write: the element written through it is */
		if (is_place(in) && !((node_cfl[n] & C_USERIDX) && !(NF(n) & F_RECVMUT))) {
			if (m) narrow_write(in, 1, NT(n));
			if (!is_direct_arg(n)) narrow_alias_root(in);
		}
		u32 g = m && is_place(in) ? global_root(in) : NONE;
		if (marked && g == NONE) error_at(NT(n), "#unsafe &mut marks a write to a global let mut");
		if (!marked && g != NONE && (NF(n) & F_RECVMUT)) error_at(NT(n), "%s is a global: write #unsafe before the mut, #unsafe mut %s.f(...)", str_of(decls.v[g].name), str_of(decls.v[g].name));
		else if (!marked && g != NONE && !(node_cfl[n] & C_USERIDX)) error_at(NT(n), "%s is a global, write #unsafe &mut", str_of(decls.v[g].name));
		else if (!marked && g != NONE) error_at(NT(n), "%s is a global, write #unsafe set", str_of(decls.v[g].name));
		else if (!is_place(in)) {
			if (m) error_at(NT(n), "cannot take &mut of a temporary");
			node_cfl[n] |= C_TEMP;
			if (type_is_own(it) && reach) error_at(NT(n), "result not consumed");
		} else if (m && !writable(in)) {
			/* an &mut the checker wrote for x[i] or for mut: say it as set does */
			int made = (node_cfl[n] & C_USERIDX) != 0;
			if (NK(in) == N_IDENT && decls.v[node_ref[in]].kind == D_PARAM) error_at(NT(n), made ? "%s is a parameter; parameters are read-only: take %s" : "cannot take &mut of %s: parameters are read-only; take %s and pass it on", str_of(NA(in)), param_mut_hint(node_ref[in]));
			else if (NK(in) == N_IDENT) error_at(NT(n), made ? "%s is not let mut: declare it let mut" : "cannot take &mut of %s: it is not let mut; declare it let mut", str_of(NA(in)));
			else error_at(NT(n), made ? "read-only place" : "cannot take &mut of a read-only place");
		}
		if (NK(in) == N_IDENT && node_ref[in] != NONE && decls.v[node_ref[in]].kind == D_STATIC) {}
		t = set_type(n, type_ptr(it, m));
		break;
	}
	case N_MARK: {
		if (NX(n) == MARK_MUT) {
			error_at(NT(n), "mut marks a pointer argument: f(mut p)");
			t = set_type(n, check_expr(NA(n), exp));
			break;
		}
		u32 in = NA(n);
		TypeId it = check_expr(in, exp);
		if (reach && type_is_own(it)) {
			int ex; u32 p = place_path(in, &ex);
			if (p != NONE && ex) path_consume(p, NT(n));
			else if (p != NONE) error_at(NT(n), "cannot consume a part of %s that is not own", path_name(p));
			else if (is_place(in)) {
				u32 d = NK(in) == N_IDENT ? node_ref[in] : NONE;
				if (d != NONE && (decls.v[d].flags & DF_BORROW)) error_at(NT(n), "%s is borrowed here and cannot be consumed; match with own", str_of(decls.v[d].name));
				else if (d != NONE && decls.v[d].kind == D_STATIC) error_at(NT(n), "a global cannot be consumed");
				else if (node_cfl[in] & C_NARROW) error_at(NT(n), "cannot consume a narrowed view; match with own");
				else error_at(NT(n), "cannot consume through *mut, use replace, pop or swap_remove");
			}
		}
		t = set_type(n, it);
		if (node_conv[in] != NONE) { node_type[n] = node_conv[in]; t = node_conv[in]; }
		break;
	}
	case N_UN: {
		int op = NX(n);
		if (fold_const(n, exp, &t)) break;
		if (op == T_MINUS) {
			if (NK(NA(n)) == N_INT) { t = check_int_lit(NA(n), exp, 1); if (!type_is_signed(t)) error_at(NT(n), "-%llu does not fit %s", (unsigned long long)nums.v[NA(NA(n))], type_str(t)); }
			else t = check_value(NA(n), lit_target(exp), MV_BORROW);
			if (op_overloadable(t)) {
				/* -v on a struct is op_neg(v) */
				if (lookup_op("op_neg", t) == NONE) { error_at(NT(n), "%s has no -, write op_neg", type_str(t)); t = T_BAD_ID; }
				else {
					u32 rec = extra.n; vpush(extra, 0);
					NK(n) = N_DOTCALL; NT(n) = synth_tok(NT(n), "op_neg"); NB(n) = rec;
					node_cfl[n] |= C_USERIDX;
					t = check_expr(n, exp);
					break;
				}
			}
			if (!type_is_num(t) && types.v[t].kind != TY_BAD) error_at(NT(n), "- needs a number");
			else if (type_is_int(t) && !type_is_signed(t) && NK(NA(n)) != N_INT) error_at(NT(n), "- needs a signed number, not %s; write wrapping_sub(0, x)", type_str(t));
		} else if (op == T_NOT) { check_value(NA(n), T_BOOL_ID, MV_BORROW); t = T_BOOL_ID; }
		else { t = check_value(NA(n), lit_target(exp), MV_BORROW); if (!type_is_int(t) && types.v[t].kind != TY_BAD) error_at(NT(n), "~ needs an integer"); }
		t = set_type(n, t);
		break;
	}
	case N_BIN: if (!fold_const(n, exp, &t)) t = check_bin(n, exp); break;
	case N_CALL: case N_DOTCALL: {
		u32 save = narrow_call_node;
		narrow_call_node = is_ctor_call(n) ? NONE : n;
		t = check_call(n, exp);
		narrow_call_node = save;
		narrow_call(n);
		break;
	}
	case N_TYPEREF: {
		TypeId save_hint = generic_hint;
		if (exp != NONE) generic_hint = types.v[exp].kind == TY_OPT ? types.v[exp].a : exp;
		TypeId ty = resolve_type_name(NA(n), 1);
		generic_hint = save_hint;
		Type *tt = &types.v[ty];
		if (tt->kind == TY_STRUCT) type_layout(ty, NT(n));
		if (tt->kind == TY_BAD) t = T_BAD_ID;
		else if (tt->kind == TY_STRUCT && types.v[ty].count == 0) t = ty;
		else { error_at(NT(n), "%s is a type; build a value with %s(...)", type_str(ty), type_str_bare(ty)); t = T_BAD_ID; }
		t = set_type(n, t);
		break;
	}
	case N_IF: t = check_if(n, exp, 1); break;
	case N_IFAS: t = check_ifas_v(n, exp, 1); break;
	case N_IFLET: t = check_iflet_v(n, exp, 1); break;
	case N_MATCH: t = check_match(n, exp, 1); break;
	case N_ORELSE: t = check_orelse(n, exp); break;
	case N_ARRAYLIT: t = check_arraylit(n, exp); break;
	case N_FIXEDLIT: t = check_fixedlit(n); break;
	case N_ANONLIT: t = check_anonlit(n, exp); break;
	case N_CAST: t = check_cast(n); break;
	case N_HERE: t = set_type(n, T_SOURCELOC); break;
	case N_SIZEOF: { TypeId st = resolve_type(NA(n)); type_layout(st, NT(n)); node_aux[n] = types.v[st].size; t = set_type(n, T_INT_ID); break; }
	case N_UNSAFE: {
		u32 in = NA(n);
		if (NK(in) != N_CALL && NK(in) != N_DOTCALL) { error_at(NT(n), "#unsafe marks a call to an extern"); t = check_expr(in, exp); break; }
		in_unsafe = 1;
		t = check_expr(in, exp);
		if (in_unsafe) { in_unsafe = 0; }
		int is_forget = (node_cfl[in] & C_BUILTIN) && bi_is_marked((int)node_ref[in]);
		int user = node_ref[in] != NONE && !(node_cfl[in] & C_BUILTIN) && (decls.v[node_ref[in]].kind == D_EXTERN || (decls.v[node_ref[in]].kind == D_FN && sigs.v[decls.v[node_ref[in]].aux].is_unsafe));
		if (!is_forget && !user) error_at(NT(n), "#unsafe marks a call to an extern, an #unsafe fn, forget or an unsafe mem:: function");
		t = set_type(n, t);
		break;
	}
	case N_IN: {
		u32 d = NA(n);
		TypeId dt = check_expr(d, NONE);
		int dk = types.v[dt].kind;
		if (!names_global(d) && dk != TY_BAD && dk != TY_PTR && dk != TY_ARRAY && dk != TY_SLICE && dk != TY_STR && dk != TY_STRING && dk != TY_MAP && dk != TY_POOL && dk != TY_CHANNEL)
			error_at(NT(d), "in takes a pointer, a global, or an Array, Slice, Map, String, Str or Pool, not %s", type_str(dt));
		t = set_type(n, check_expr(NB(n), exp));
		break;
	}
	case N_ARENA:   /* arena { ... } as a value: the block's last value moves out to the arena around it */
		arena_depth++;
		t = check_block_value(NA(n), exp);
		arena_depth--;
		t = set_type(n, t);
		break;
	case N_BLOCKEXPR: error_at(NT(n), "a block is only an argument to a #block parameter"); t = set_type(n, T_BAD_ID); break;
	case N_NAMED: error_at(NT(n), "a named argument outside a call"); t = check_expr(NA(n), exp); break;
	case N_VSWITCH: error_at(NT(n), "x == { cases } goes after if: if x == { 1 { ... } else { ... } }"); t = set_type(n, T_BAD_ID); break;
	default: error_at(NT(n), "expected an expression"); t = set_type(n, T_BAD_ID); break;
	}
	suppress_use = sup;
	node_cfl[n] |= 4096;
	return t;
}

static TypeId check_value(u32 n, TypeId exp, int mv) {
	TypeId t = check_expr(n, exp);
	if (reach && type_is_own(t) && NK(n) != N_MARK) {
		if (is_place(n)) {
			if (mv == MV_MOVE) {
				const char *nm = NK(n) == N_IDENT ? str_of(NA(n)) : "x";
				error_at(NT(n), "%s is own, write own %s", type_str_bare(t), nm);
			} else if (mv == MV_RET) {
				int ex; u32 p = place_path(n, &ex);
				if (p != NONE && ex) path_consume(p, NT(n));
				else error_at(NT(n), "cannot move this own value out, use replace or pop");
			}
		} else if (mv == MV_BORROW && NK(n) != N_IF && NK(n) != N_MATCH && NK(n) != N_ORELSE) {
			error_at(NT(n), "result not consumed");
		}
	}
	if (exp != NONE && types.v[t].kind != TY_NEVER) {
		if (coerce(n, t, exp, NT(n))) return exp;
	}
	return t;
}

/* ======================================================================
 * Statements
 * ====================================================================== */

static TypeId check_block(u32 n) {
	if (NK(n) != N_BLOCK) { check_branch(n, NONE, 0); return reach ? T_NOTHING_ID : T_NEVER_ID; }
	scope_push();
	for (u32 i = 0; i < NB(n); i++) check_stmt(extra.v[NA(n) + i]);
	scope_pop(NT(n));
	return set_type(n, reach ? T_NOTHING_ID : T_NEVER_ID);
}

static TypeId check_block_value(u32 n, TypeId exp) {
	if (NK(n) != N_BLOCK) return check_value(n, exp, MV_MOVE);
	scope_push();
	u32 cnt = NB(n);
	TypeId t = T_NOTHING_ID;
	for (u32 i = 0; i + 1 < cnt; i++) check_stmt(extra.v[NA(n) + i]);
	if (cnt) {
		u32 last = extra.v[NA(n) + cnt - 1];
		if (NK(last) == N_EXPRSTMT) { t = check_value(NA(last), exp, MV_MOVE); node_type[last] = t; node_aux[n] = 1; }
		else {
			check_stmt(last);
			if (reach) { if (exp != NONE && exp != T_NOTHING_ID) error_at(NT(last), "the block must end in a value of type %s, or leave", type_str(exp)); t = T_NOTHING_ID; }
			else t = T_NEVER_ID;
		}
	} else if (exp != NONE && exp != T_NOTHING_ID) error_at(NT(n), "the block must end in a value of type %s, or leave", type_str(exp));
	if (!reach) t = T_NEVER_ID;
	scope_pop(NT(n));
	return set_type(n, t);
}

static void check_let(u32 n) {
	TypeId dt = NB(n) != NONE ? resolve_type(NB(n)) : NONE;
	TypeId t = check_value(NA(n), dt, MV_MOVE);
	if (dt == NONE) {
		dt = decay(t);
		if (dt != t) coerce(NA(n), t, dt, NT(n));
		if (types.v[t].kind == TY_NONE_LIT) { error_at(NT(n), "cannot infer the type of none, write let x: ?T = none"); dt = T_BAD_ID; }
		if (types.v[t].kind == TY_NOTHING) { error_at(NT(n), "%s has no value", "this expression"); dt = T_BAD_ID; }
		if (types.v[t].kind == TY_NEVER) dt = T_BAD_ID;
	}
	int mut = (NF(n) & F_MUT) != 0, own = (NF(n) & F_OWN) != 0;
	/* an own binding says so at the name, and is writable like an own parameter */
	if (types.v[dt].kind != TY_BAD && types.v[dt].kind != TY_NEVER) {
		const char *nm = str_of(TOKSTR(NT(n)));
		if (type_is_own(dt) && !own) error_at(NT(n), "%s is own, write let own %s", type_str_bare(dt), nm);
		else if (own && !type_is_own(dt) && inst_ctx == NONE) error_at(NT(n), "%s is plain: write let %s or let mut %s", type_str(dt), nm, nm);
	}
	if (own) mut = 1;
	if (mut) check_launder(NA(n), t, NT(NA(n)));
	node_ref[n] = declare_local(D_LOCAL, TOKSTR(NT(n)), dt, NT(n), mut ? DF_MUT : DF_RO);
	/* an immutable binding of an outer value (a copy, a constructor of copies) stays outer */
	if (!mut && (types.v[dt].flags & TF_HOLDS_MEM)) decls.v[node_ref[n]].vdepth = (u32)value_depth(NA(n));
	if (NA(n) != NONE && type_has_ptr(dt) && stack_addr(NA(n))) decls.v[node_ref[n]].flags |= DF_STACKPTR;
	if (NA(n) != NONE && (types.v[dt].flags & TF_HOLDS_MEM) && stack_view(NA(n))) decls.v[node_ref[n]].flags |= DF_STACKVIEW;
	if (NA(n) != NONE && (types.v[dt].flags & TF_HOLDS_MEM)) decls.v[node_ref[n]].flags |= fresh_flags(NA(n));
	node_type[n] = dt;
}

static void check_set(u32 n) {
	u32 place = NA(n), val = NB(n);
	int op = NX(n);
	suppress_use = 1;
	write_ctx = 1;
	int marked = (NF(n) & F_UNSAFEFN) != 0;
	global_ok = marked;
	TypeId pt = check_expr(place, NONE);
	global_ok = 0;
	write_ctx = 0;
	suppress_use = 0;
	if (!is_place(place)) { error_at(NT(place), "cannot assign to this"); check_expr(val, NONE); return; }
	u32 g = global_root(place);
	if (marked && g == NONE) error_at(NT(n), "#unsafe set marks a write to a global let mut");
	if (!marked && g != NONE) error_at(NT(n), "%s is a global, write #unsafe set", str_of(decls.v[g].name));
	else if (!writable(place)) {
		u32 root = place_root(place);
		if (root != NONE && root < decls.n) {
			u32 d = root;
			StrId nm = decls.v[d].name;
			if (decls.v[d].kind == D_PARAM) error_at(NT(place), "%s is a parameter; parameters are read-only: copy it into a let mut, or take %s to write the caller's", str_of(nm), param_mut_hint(d));
			else if (decls.v[d].kind == D_STATIC) error_at(NT(place), "%s is a global let, it does not change", str_of(nm));
			else error_at(NT(place), "%s is not let mut: declare it let mut", str_of(nm));
		} else if (0) {
			u32 d = node_ref[place];
			if (decls.v[d].kind == D_PARAM) error_at(NT(place), "%s is a parameter; parameters are read-only", str_of(NA(place)));
			else if (decls.v[d].kind == D_STATIC) error_at(NT(place), "%s is a global let, it does not change", str_of(NA(place)));
			else error_at(NT(place), "%s is not let mut", str_of(NA(place)));
		} else if (node_cfl[place] & C_RO) {
			/* name the binding the pointer was read from, and the mark it needs */
			u32 b = place;
			while (NK(b) == N_FIELDX || NK(b) == N_INDEX || NK(b) == N_DEREF) b = NA(b);
			if (NK(b) == N_IDENT && node_ref[b] != NONE && (node_cfl[b] & C_NARROW_PTR))
				error_at(NT(place), "read-only: narrow with if mut %s as ... to write through it", str_of(NA(b)));
			else if (NK(b) == N_IDENT && node_ref[b] != NONE && decls.v[node_ref[b]].kind == D_LOCAL)
				error_at(NT(place), "read-only: %s needs mut to write through it (let mut, for mut, if let mut, { mut x => })", str_of(NA(b)));
			else error_at(NT(place), "read-only, reached through a read-only value");
		}
		else error_at(NT(place), "read-only place");
	}
	if (op != T_EQ) {
		TypeId vt = check_value(val, type_is_num(pt) ? pt : NONE, MV_BORROW);
		if (!type_is_num(pt) && types.v[pt].kind != TY_BAD) {
			if (op == T_PLUSEQ && types.v[pt].kind == TY_STRING) error_at(NT(n), "a String has no +=: write mut %s.push_str(%s)", arg_text(place), arg_text(val));
			else if (types.v[pt].kind == TY_PTR && types.v[pt].b && type_is_num(types.v[pt].a)) error_at(NT(n), "%s is a %s: write set *%s %s %s", arg_text(place), type_str(pt), arg_text(place), tok_name(op), arg_text(val));
			else error_at(NT(n), "%s needs a number", tok_name(op));
		}
		else if (type_is_num(vt) && !widen_ok(vt, pt) && vt != pt) {}
		use_place(place);
		narrow_write(place, 0, NT(n));
		return;
	}
	int e0 = n_errors;
	TypeId vt = check_value(val, pt, MV_MOVE);
	if (n_errors == e0) check_launder(val, vt, NT(val));
	int e1 = n_errors;
	check_escape(val, pt, place_root_depth(place), NT(val));
	check_stack_escape(val, pt, place, NT(val));
	if (n_errors == e1) {
		if (place_outside(place)) check_fresh_store(val, pt, store_dest(place), NT(val));
		else taint_local(place, val, pt);
	}
	narrow_write(place, 0, NT(n));
	if (type_is_own(pt) && reach) {
		int ex; u32 p = place_path(place, &ex);
		TypeId mt = NK(place) == N_INDEX ? node_type[NA(place)] : NONE;
		if (mt != NONE && types.v[mt].kind == TY_PTR) mt = types.v[mt].a;
		if (p != NONE && ex) path_assign(p, NT(n));
		else if (mt != NONE && types.v[mt].kind == TY_MAP) {}   /* set m[k] = own v: a new entry; the key there already is a panic, no value is lost */
		else error_at(NT(n), "cannot overwrite an own value through a pointer or an index, use replace");
	}
}

static void check_jump(u32 n, int is_break) {
	StrId label = NB(n);
	int target = -1, crossed_own = 0;
	for (u32 i = loops.n; i-- > 0;) {
		LoopCtx *l = &loops.v[i];
		if (label != NONE) {
			if (l->kind == LK_LOOP && l->label == label) { target = (int)i; break; }
			if (l->kind == LK_BLOCK && l->own_block) crossed_own = 1;
			continue;
		}
		target = (int)i; break;
	}
	if (target < 0) {
		if (label != NONE) error_at(NT(n), "no loop labelled %s", str_of(label));
		else error_at(NT(n), "nothing to %s", is_break ? "break" : "continue");
		reach = 0;
		return;
	}
	LoopCtx *l = &loops.v[target];
	if (l->kind == LK_BLOCK && is_break) {
		if (!l->block_breakable) error_at(NT(n), "nothing to break: the block is not called inside a loop");
		if (l->own_block) error_at(NT(n), "break would leave the remaining own values unconsumed");
	}
	if (crossed_own) error_at(NT(n), "break would leave the remaining own values unconsumed");
	check_consumed_from(l->locals_mark, NT(n), is_break ? "before break" : "before continue");
	if (reach) {
		if (!is_break || l->is_while || l->kind == LK_BLOCK) loop_state_check(l, NT(n), is_break ? "break: the loop" : "continue: the loop");
		else if (!l->has_brk) { l->brk = snap_take(); l->has_brk = 1; }
		else for (u32 p = 0; p < l->brk.n; p++) if (snap_bit(&l->brk, p) != bit(p)) { error_at(NT(n), "%s consumed at one break but not at another", path_name(p)); break; }
	}
	reach = 0;
}

static void push_loop(int kind, StrId label, int is_while) {
	LoopCtx lc = {0};
	lc.kind = kind; lc.label = label; lc.locals_mark = locals.n; lc.entry = snap_take(); lc.is_while = is_while;
	lc.arena = arena_depth; lc.block_ret = T_NOTHING_ID; lc.narrow_ev0 = narrow_ev;
	vpush(loops, lc);
}
static void pop_loop(u32 tok, int is_while) {
	LoopCtx *l = &loops.v[loops.n - 1];
	narrow_loop_end(l->narrow_ev0);
	if (reach) loop_state_check(l, tok, "the loop");
	if (is_while) { snap_restore(l->entry); reach = 1; }
	else if (l->has_brk) { snap_restore(l->brk); reach = 1; }
	else reach = 0;
	snap_free(&l->entry); if (l->has_brk) snap_free(&l->brk);
	loops.n--;
}

static void check_block_body(u32 *ptoks_in, u32 np, u32 body, TypeId bt, int kind_block, int own_block, int breakable, u32 tok, u32 rec_out) {
	/* ptoks_in may point into extra, which grows below */
	u32 ptoks[16];
	for (u32 i = 0; i < np && i < 16; i++) ptoks[i] = ptoks_in[i];
	int src_flags = block_src_flags;
	block_src_flags = DF_FOREIGN;
	push_loop(kind_block ? LK_BLOCK : LK_LOOP, NONE, 1);
	LoopCtx *l = &loops.v[loops.n - 1];
	l->own_block = own_block; l->block_breakable = breakable;
	TypeId ret = types.v[bt].b;
	l->block_ret = ret;
	scope_push();
	for (u32 i = 0; i < np && i < types.v[bt].count; i++) {
		TField f = tfields.v[types.v[bt].fields + i];
		int own = f.offset && type_is_own(f.type);
		/* like let: read-only unless written `mut name` or handed over as own */
		u32 tk = ptoks[i] & ~MUT_BIT;
		int fl = (own || (ptoks[i] & MUT_BIT)) ? DF_MUT : DF_RO;
		u32 d = declare_local(D_LOCAL, TOKSTR(tk), f.type, tk, fl);
		if (types.v[f.type].flags & TF_HOLDS_MEM) decls.v[d].flags |= src_flags;
		if (rec_out != NONE) extra.v[rec_out + i] = d;
	}
	if (ret != T_NOTHING_ID && ret != NONE) check_block_value(body, ret);
	else check_block(body);
	scope_pop(tok);
	pop_loop(tok, 1);
}

enum { FK_RANGE, FK_ARRAY, FK_ARRAY_PTR, FK_MAP, FK_MAP_PTR, FK_STR, FK_FREE, FK_DRAIN, FK_INLINE, FK_SPLIT };
enum { FK_POOL = 102, FK_POOL_PTR, FK_POOL_FREE };   /* for over a Pool: read-only slots, writable slots, a consumed pool */
enum { FK_CHAN = 105 };   /* for over a Channel: every message until it is closed and empty */
enum { FK_MAP_FREE = 106 };   /* for k, v in free(own m): the map consumed, each own value handed over */
enum { FK_FIXED = 100, FK_FIXED_PTR };   /* for over a [N]T */

/* is the for's iterator a builtin iteration or a call of an inline function? */
/* a plain pub function of the prelude (is_digit, join, split_each), callable by its bare name; builtins are found before this */
static int prelude_fn(StrId name) {
	u32 pre[] = {prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod};
	for (u32 i = 0; i < 5; i++) {
		if (pre[i] >= mods.n) continue;
		int d = module_lookup(pre[i], name);
		if (d >= 0 && decls.v[d].kind == D_FN && (decls.v[d].flags & DF_PUB) && !(decls.v[d].flags & DF_BUILTIN)) return d;
	}
	return -1;
}

/* the first argument's type, checked once: a call inside it gathers its own arguments into argbuf, so ours are kept */
static COLD TypeId peek_first_arg(void) {
	u32 cn0 = call_nargs, *keep = xrealloc(NULL, (cn0 + 1) * sizeof *keep);
	memcpy(keep, call_args, cn0 * sizeof *keep);
	TypeId rt0 = recv_type_peek(keep[0]);
	argbuf.n = 0; for (u32 i = 0; i < cn0; i++) vpush(argbuf, keep[i]);
	call_args = argbuf.v; call_nargs = cn0;
	free(keep);
	return rt0;
}
/* a bare name two prelude modules declare, contains(s, "x") and contains(xs, 2): the first argument's type picks */
static COLD int prelude_by_arg_slow(StrId name, int d) {
	u32 f = lookup_fn_for_dot(name, peek_first_arg());
	return f != NONE ? (int)f : d;
}
/* a bare name both the prelude and a used module declare, fill(mut frame, ...) with use tui and the prelude's
   fill(&mut xs, 0): the first argument's type picks, as x.fill() would; when it decides nothing, the use wins */
static COLD int prelude_or_use(StrId name, int d) {
	int u = use_lookup(cur_mod, name, NONE);
	if (u < 0 || u == d || decls.v[u].kind != D_FN) return d;
	u32 f = lookup_fn_for_dot(name, peek_first_arg());
	return f == (u32)d ? d : u;
}
/* a prelude function a bare call reaches: as_bytes, ptr and slice are builtins only a dot-call reaches */
static int prelude_bare_fn(int p, StrId name) {
	if (p < 0 || decls.v[p].kind != D_FN || !(decls.v[p].flags & DF_PUB)) return 0;
	return !(decls.v[p].flags & DF_BUILTIN) || (bi_ids[decls.v[p].aux2] == name && decls.v[p].aux2 != BI_SLICE);
}
/* what function d's first parameter takes, roughly: a type's name, or one of these */
enum { FIRST_NONE = NONE, FIRST_ANY = NONE - 1, FIRST_SEQ = NONE - 2, FIRST_TEXT = NONE - 3, FIRST_NUM = NONE - 4 };   /* T; [T], Array, [N]T; Str, String; a number */
static StrId fn_first_kind(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return FIRST_NONE;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) == N_TY_FIXED) return FIRST_SEQ;
	if (NK(pn) == N_TY_NUM) return FIRST_NUM;
	if (NK(pn) != N_TY_NAME) return FIRST_NONE;
	StrId first = extra.v[NB(pn) + 1];
	u32 prec = decl_tparams(d, NULL);
	if (prec != NONE) for (u32 i = 0; i < extra.v[prec]; i++) if (extra.v[prec + 1 + i] == first) return FIRST_ANY;
	if (first == S_Slice || first == S_Array) return FIRST_SEQ;
	if (first == S_Str || first == S_String) return FIRST_TEXT;
	return first;
}
/* the prelude's min[T], clamp[T], hex[T] and the like need numbers; clone, some, ok and forget take anything */
static StrId prelude_first_kind(u32 p) {
	StrId k = fn_first_kind(p);
	int bi = (decls.v[p].flags & DF_BUILTIN) ? decls.v[p].aux2 : BI_NONE;
	return k == FIRST_ANY && bi != BI_CLONE && bi != BI_FORGET && bi != BI_SOME && bi != BI_OK ? FIRST_NUM : k;
}
static int first_kind_accepts(StrId k, TypeId t) {
	int tk = types.v[t].kind;
	if (k == FIRST_SEQ) return tk == TY_ARRAY || tk == TY_FIXED || tk == TY_SLICE;
	if (k == FIRST_TEXT) return tk == TY_STR || tk == TY_STRING;
	if (k == FIRST_NUM) return type_is_num(t);
	return k == FIRST_ANY || (k != FIRST_NONE && (types.v[t].name == k || type_nominal(t) == k));
}
/* split(p: Str, ...) as the declaration starts: the name and the first parameter as written */
static COLD const char *fn_head_text(u32 d, char *buf, size_t cap) {
	u32 rec = NA(decls.v[d].node), np = extra.v[rec + 1];
	if (np == 0) { snprintf(buf, cap, "%s()", str_of(decls.v[d].name)); return buf; }
	u32 t0 = NT(extra.v[extra.v[rec]]), mod = toks.v[t0].mod, k = t0;
	for (int depth = 0; k + 1 < mods.v[mod].tok_end; k++) {
		int tk = toks.v[k + 1].kind;
		if (depth == 0 && (tk == T_COMMA || tk == T_RPAREN)) break;
		if (tk == T_LPAREN || tk == T_LBRACK) depth++;
		else if (tk == T_RPAREN || tk == T_RBRACK) depth--;
	}
	int len = (int)(toks.v[k].off + tok_len(k) - toks.v[t0].off);
	snprintf(buf, cap, "%s(%.*s%s)", str_of(decls.v[d].name), len, mods.v[mod].src + toks.v[t0].off, np > 1 ? ", ..." : "");
	return buf;
}
/* A bare name both this module and the prelude declare: the first argument's type picks, get(&b, 0) with this
   module's get(b: *Bag, ...) and get(&m, "k") on a Map. When both take that type it is an error, never a silent
   pick. Only a place is peeked, its type not depending on an expected one; for any other argument, both
   functions' first parameters are compared instead. -1 for the prelude's, which the caller then finds; -2 after the error. */
static COLD int prelude_or_own(StrId name, int own, u32 tok) {
	StrId ok = fn_first_kind((u32)own);
	if (ok == FIRST_NONE) return own;   /* a first parameter we do not compare, *fn() or ?T: this module's */
	u32 pre[] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod};
	int any = 0;
	for (u32 i = 0; i < 5; i++) if (pre[i] < mods.n && prelude_bare_fn(module_lookup(pre[i], name), name)) any = 1;
	if (!any) return own;
	u32 a = call_args[0];
	while (NK(a) == N_ADDR || NK(a) == N_MARK) a = NA(a);
	int k = NK(a), place = k == N_IDENT || k == N_FIELDX || k == N_INDEX || k == N_DEREF || k == N_STR;
	TypeId t = NONE;
	if (place) {
		t = peek_first_arg();
		if (types.v[t].kind == TY_PTR) t = types.v[t].a;
		if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
		if (types.v[t].kind == TY_BAD) return own;
	}
	int p = -1;
	for (u32 i = 0; i < 5 && p < 0; i++) {
		if (pre[i] >= mods.n) continue;
		int e = module_lookup(pre[i], name);
		if (!prelude_bare_fn(e, name)) continue;
		StrId ek = prelude_first_kind((u32)e);
		if (place ? first_kind_accepts(ek, t) : ek != FIRST_NONE && (ok == FIRST_ANY || ek == FIRST_ANY || ok == ek)) p = e;
	}
	if (p < 0) return own;
	if (place && !first_kind_accepts(ok, t)) return -1;
	char ob[160], pb[160];
	const char *m = mod_shown(decls.v[p].mod);
	error_at(tok, "%s matches both this module's %s and the prelude's %s::%s: rename this module's function, or write %s::%s to call the prelude's",
		str_of(name), fn_head_text((u32)own, ob, sizeof ob), m, fn_head_text((u32)p, pb, sizeof pb), m, str_of(name));
	return -2;
}
static int prelude_by_arg(StrId name, int d) {
	u32 pre[] = {prelude_mod, prelude_core_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod};
	u32 dm = toks.v[decls.v[d].tok].mod;
	for (u32 i = 0; i < 5; i++) {
		if (pre[i] >= mods.n || pre[i] == dm) continue;
		int e = module_lookup(pre[i], name);
		if (e >= 0 && e != d && decls.v[e].kind == D_FN && (decls.v[e].flags & DF_PUB) && !(decls.v[e].flags & DF_BUILTIN)) return prelude_by_arg_slow(name, d);
	}
	return d;
}

static int iter_is_special(u32 call, StrId *name, int *is_dot) {
	*is_dot = NK(call) == N_DOTCALL;
	u32 d = NONE;
	if (NK(call) == N_CALL && NK(NA(call)) == N_IDENT) {
		StrId nm = NA(NA(call));
		*name = nm;
		if (lookup_local(nm) >= 0) return 0;
		int md = module_lookup(cur_mod, nm);
		if (md < 0 && parsed_use) md = use_lookup(cur_mod, nm, NONE);
		if (md < 0) md = prelude_fn(nm);
		if (md < 0) return 1; /* a builtin name, checked later */
		d = (u32)md;
	} else if (NK(call) == N_CALL && NK(NA(call)) == N_QUAL) {
		u32 m = lookup_import(cur_mod, NA(NA(call)), NT(NA(call)));
		if (m == NONE) return 0;
		int md = module_lookup(m, NB(NA(call)));
		*name = NB(NA(call));
		if (md < 0) return 0;
		d = (u32)md;
	} else if (NK(call) == N_DOTCALL) {
		*name = TOKSTR(NT(call));
		TypeId rt = recv_type_peek(NA(call));
		d = lookup_for_call(call, *name, rt);
		if (d == NONE) return 1;
	} else return 0;
	if (decls.v[d].flags & DF_BUILTIN) {
		/* a for-loop source the compiler runs: free, split, each. Any other builtin's result is a value to loop over, as a.slice(i, j) or s.as_bytes() */
		u32 b = decls.v[d].aux2;
		return b == BI_EACH || b == BI_EACH_INDEXED || b == BI_SPLIT || b == BI_FREE || b == BI_DRAIN || b == BI_POOL_EACH || b == BI_POOL_EACH_MUT || b == BI_POOL_FREE || b == BI_CHAN_EACH;
	}
	return decls.v[d].kind == D_FN && (decls.v[d].flags & DF_INLINE);
}

/* `for x in v` over a user type calls its each function, `for mut x in v` its each_mut:
   the iterator becomes the dot-call v.each() and the loop goes on as one over an inline function */
static u32 overload_iter(u32 iter, u32 iter_slot, int want_mut) {
	u32 inner = iter;
	int mark = 0;   /* 1 mut x, 2 &mut x, 3 &x */
	if (NK(inner) == N_MARK && NX(inner) == MARK_MUT) { inner = NA(inner); mark = 1; }
	else if (NK(inner) == N_ADDR) { inner = NA(inner); mark = (NF(iter) & F_MUT) ? 2 : 3; }
	TypeId bt = recv_type_peek_w(inner, want_mut);
	if (!is_user_type(bt)) return iter;
	TypeId ub = types.v[bt].kind == TY_PTR ? types.v[bt].a : bt;
	const char *fn = want_mut ? "each_mut" : "each";
	if (lookup_fn_overload(intern_c(fn), bt) == NONE) {
		error_at(NT(iter), "cannot iterate over %s: it has no %s function, in this module or in its own", type_str(ub), fn);
		return NONE;
	}
	int isptr = types.v[bt].kind == TY_PTR;
	if (want_mut) {
		if (mark == 3) error_at(NT(iter), "&a is read-only: write &mut a");
		else if (mark == 0) error_at(NT(iter), isptr ? "for mut needs mut a" : "for mut needs &mut a");
		else if (mark == 1 && !isptr) error_at(NT(iter), "mut a needs a *mut pointer: write &mut a");
		else if (mark == 2 && isptr) error_at(NT(iter), "a is a pointer: write for mut p in mut a");
	} else if (mark == 1 || mark == 2) error_at(NT(iter), "write for mut p in &mut a");
	u32 call = mk_dotcall(NT(iter), fn, want_mut ? mk_mut_recv(NT(iter), inner, bt) : iter, NULL, 0);
	extra.v[iter_slot] = call;
	return call;
}

static void check_for(u32 n) {
	u32 rec = NA(n);
	u32 nv = extra.v[rec];
	u32 vtoks[8];
	for (u32 i = 0; i < nv && i < 8; i++) vtoks[i] = extra.v[rec + 1 + i];
	u32 iter = extra.v[rec + 1 + nv], body = extra.v[rec + 2 + nv];
	StrId label = extra.v[rec + 3 + nv];
	int kind = -1;
	TypeId vtypes[4] = {T_BAD_ID, T_BAD_ID, T_BAD_ID, T_BAD_ID};
	int vflags[4] = {DF_RO, DF_RO, DF_RO, DF_RO};
	u32 cont = iter;
	int mutp = 0;
	StrId bname; int is_dot;
	u32 ev0 = narrow_ev;
	int no_iter = 0;   /* the iterator was an error already: only the body is checked */
	if (!(NK(iter) == N_BIN && (NX(iter) == T_DOTDOT || NX(iter) == T_DOTDOTEQ)) && NK(iter) != N_CALL && NK(iter) != N_DOTCALL) {
		u32 over = overload_iter(iter, rec + 1 + nv, nv >= 1 && (vtoks[nv - 1] & MUT_BIT));
		if (over == NONE) { no_iter = 1; kind = FK_RANGE; } else iter = over;
	}
	if (no_iter) {
	} else if (NK(iter) == N_BIN && (NX(iter) == T_DOTDOT || NX(iter) == T_DOTDOTEQ)) {
		kind = FK_RANGE;
		TypeId t = check_pair(NA(iter), NONE, NB(iter), NONE, NT(iter));
		if (!type_is_int(t) && types.v[t].kind != TY_BAD) error_at(NT(iter), "a range needs integers");
		if (type_is_int(t) && is_lit(NA(iter)) && is_lit(NB(iter))) {
			CVal lo, hi;
			if (!const_eval(NA(iter), 0, t, &lo) && !const_eval(NB(iter), 0, t, &hi) && lo.i > hi.i)
				error_at(NT(iter), "a range counts upward; descending literal bounds are empty: use let mut i = start; while i > end { set i -= 1; ... }");
		}
		set_type(iter, t);
		vtypes[0] = t;
		if (nv != 1) error_at(NT(n), "a range gives one variable");
	} else if ((NK(iter) == N_CALL || NK(iter) == N_DOTCALL) && iter_is_special(iter, &bname, &is_dot)) {
		const char *nm = str_of(bname);
		int is_free = !strcmp(nm, "free"), is_drain = !strcmp(nm, "drain"), is_split = !strcmp(nm, "split_byte");
		int is_each = !strcmp(nm, "each"), is_eachi = !strcmp(nm, "each_indexed");
		int builtin_name = is_free || is_drain || is_split || is_each || is_eachi;
		int user = 0;
		/* the declaration the callee names, when it is a #builtin fn of std */
		u32 bdecl = NONE;
		/* a bare name a use brings in: the declaration of the used module */
		int used = -1;
		if (builtin_name && parsed_use && !is_dot && NK(NA(iter)) == N_IDENT && lookup_local(bname) < 0 && module_lookup(cur_mod, bname) < 0) used = use_lookup(cur_mod, bname, NONE);
		if (is_dot) { TypeId rt = recv_type_peek(NA(iter)); u32 fd = lookup_for_call(iter, bname, rt); if (fd != NONE && (decls.v[fd].flags & DF_BUILTIN)) bdecl = fd; }
		else if (used >= 0) { if (decls.v[used].kind == D_FN && (decls.v[used].flags & DF_BUILTIN)) bdecl = (u32)used; }
		else if (NK(NA(iter)) == N_QUAL) {
			u32 m = qual_module(cur_mod, NA(NA(iter)));
			if (m != NONE) { int fd = module_lookup(m, NB(NA(iter))); if (fd >= 0 && decls.v[fd].kind == D_FN && (decls.v[fd].flags & DF_BUILTIN)) bdecl = (u32)fd; }
		}
		if (bdecl != NONE && decls.v[bdecl].aux2 == BI_POOL_FREE) kind = FK_POOL_FREE;
		else if (!builtin_name) user = 1;
		else if (bdecl != NONE) user = 0;
		else if (is_dot) { TypeId rt = recv_type_peek(NA(iter)); u32 fd = lookup_for_call(iter, bname, rt); if (fd != NONE && !(decls.v[fd].flags & DF_BUILTIN)) user = 1; }
		else if (NK(NA(iter)) != N_IDENT || module_lookup(cur_mod, bname) >= 0 || used >= 0) user = 1;
		if (!user) {
			gather_args(iter, is_dot ? NA(iter) : NONE);
			u32 args[4]; u32 na = call_nargs; for (u32 i = 0; i < na && i < 4; i++) args[i] = call_args[i];
			if (!na) { error_at(NT(iter), "%s needs an argument", nm); set_type(iter, T_BAD_ID); return; }
			node_cfl[iter] |= C_BUILTIN;
			if (kind == FK_POOL_FREE) {
				/* for x in pool::free(own p): the pool is consumed, every live element handed out */
				node_ref[iter] = BI_POOL_FREE;
				if (na != 1) error_at(NT(iter), "free takes the pool");
				if (NK(args[0]) != N_MARK || NX(args[0]) != MARK_OWN) error_at(NT(args[0]), "free consumes the pool: pool::free(own p)");
				TypeId c = check_value(args[0], NONE, MV_MOVE);
				node_cfl[args[0]] |= C_ADDR;
				if (!is_place(NK(args[0]) == N_MARK ? NA(args[0]) : args[0])) node_cfl[args[0]] |= C_TEMP;
				if (types.v[c].kind == TY_POOL) { vtypes[0] = types.v[c].a; vflags[0] = DF_MUT; }
				else if (types.v[c].kind != TY_BAD) error_at(NT(iter), "free needs a Pool, not %s", type_str(c));
				cont = args[0];
				if (nv != 1) error_at(NT(n), "free gives one variable");
			} else if (is_free || is_drain) {
				kind = is_free ? FK_FREE : FK_DRAIN;
				node_ref[iter] = is_free ? BI_FREE : BI_DRAIN;
				if (na != 1) error_at(NT(iter), "%s takes the array", nm);
				TypeId c;
				if (is_free) {
					if (NK(args[0]) != N_MARK || NX(args[0]) != MARK_OWN) error_at(NT(args[0]), "free consumes the array: free(own x)");
					c = check_value(args[0], NONE, MV_MOVE);
					node_cfl[args[0]] |= C_ADDR;
					if (!is_place(NK(args[0]) == N_MARK ? NA(args[0]) : args[0])) node_cfl[args[0]] |= C_TEMP;
				} else c = check_container_arg(args[0], 1, nm);
				if (types.v[c].kind == TY_ARRAY) {
					if (!type_is_own(types.v[c].a)) error_at(NT(iter), "%s is plain, nothing to %s: its memory belongs to the arena", type_str(c), nm);
					vtypes[0] = types.v[c].a; vflags[0] = DF_MUT;
					if (nv != 1) error_at(NT(n), "%s gives one variable", nm);
				} else if (is_free && types.v[c].kind == TY_MAP) {
					/* for k, v in free(own m): the key, and the own value handed over */
					kind = FK_MAP_FREE;
					if (!type_is_own(types.v[c].b)) error_at(NT(iter), "%s is plain, nothing to free: its memory belongs to the arena", type_str(c));
					vtypes[0] = types.v[c].a; vtypes[1] = types.v[c].b; vflags[1] = DF_MUT;
					if (nv != 2) error_at(NT(n), "free of a Map gives two variables: for k, v in free(own m)");
				} else if (types.v[c].kind != TY_BAD) error_at(NT(iter), "%s needs an Array%s, not %s", nm, is_free ? " or a Map" : "", type_str(c));
				cont = args[0];
			} else if (is_split) {
				kind = FK_SPLIT;
				node_ref[iter] = BI_SPLIT;
				if (na != 2) error_at(NT(iter), "split_byte(s, sep)");
				if (na >= 1) check_value(args[0], T_STR_ID, MV_BORROW);
				if (na >= 2) check_value(args[1], T_U8_ID, MV_BORROW);
				vtypes[0] = T_STR_ID;
				cont = args[0];
			} else {
				/* explicit each / each_indexed: same as the plain forms */
				if (na != 1) error_at(NT(iter), "%s takes one container", nm);
				cont = args[0];
				iter = args[0];
				goto plain_iter;
			}
			/* not store_args: checking the arguments may have gathered a nested call's into call_args */
			u32 srec = extra.n, sn = na < 4 ? na : 4;
			vpush(extra, sn);
			for (u32 i = 0; i < sn; i++) vpush(extra, args[i]);
			node_aux[iter] = srec;
			set_type(iter, T_NOTHING_ID);
		} else {
			/* a user inline function */
			for_block_body = body; for_node_cur = n;
			TypeId rt = check_call(iter, NONE); (void)rt;
			for_node_cur = NONE;
			u32 d = node_ref[iter];
			kind = FK_INLINE;
			if (d == NONE || (node_cfl[iter] & C_BUILTIN) || !(decls.v[d].flags & DF_INLINE)) { error_at(NT(iter), "for needs a range, a container, or a function whose last parameter is a #block"); return; }
			Sig *s = &sigs.v[decls.v[d].aux];
			TypeId bt = sparams.v[s->pstart + s->np - 1].type;
			if (types.v[bt].kind != TY_BLOCK) { error_at(NT(iter), "the last parameter of %s is not a #block", str_of(decls.v[d].name)); return; }
			if (nv != types.v[bt].count) error_at(NT(n), "the block of %s takes %u variables", str_of(decls.v[d].name), types.v[bt].count);
			int own_block = 0;
			for (u32 k = 0; k < types.v[bt].count; k++) if (tfields.v[types.v[bt].fields + k].offset && type_is_own(tfields.v[types.v[bt].fields + k].type)) own_block = 1;
			int breakable = (sig_block_loops(decls.v[d].aux) >> (s->np - 1)) & 1;
			u32 drec = extra.n;
			vpush(extra, (u32)FK_INLINE); vpush(extra, nv);
			for (u32 k = 0; k < nv; k++) vpush(extra, NONE);
			push_loop(LK_LOOP, label, 1); /* a labelled break may leave the whole for */
			if (node_aux[iter] != NONE) block_src_flags = args_fresh_flags(&extra.v[node_aux[iter]], s->np - 1);
			check_block_body(vtoks, nv, body, bt, 1, own_block, breakable, NT(n), drec + 2);
			pop_loop(NT(n), 1);
			node_aux[n] = drec;
			return;
		}
	} else {
	plain_iter:;
		TypeId c;
		/* `for mut p in &mut a` is the one way to get writable element pointers (`mut a` for a *mut a): the
		   variable says it is written, the iterator says what is written. mark: 1 mut a, 2 &mut a, 3 &a */
		int want_mut = nv >= 1 && (vtoks[nv - 1] & MUT_BIT);
		int mark = 0;
		if (NK(iter) == N_MARK && NX(iter) == MARK_MUT) mark = 1;
		else if (NK(iter) == N_ADDR) mark = (NF(iter) & F_MUT) ? 2 : 3;
		if (mark == 1 || mark == 2) iter = NA(iter);   /* the mark is syntax: the container is typed without it */
		if (mark == 3 && want_mut) error_at(NT(iter), "&a is read-only: write &mut a");
		else if (!want_mut && (mark == 1 || mark == 2)) error_at(NT(iter), "write for mut p in &mut a");
		if (NK(iter) == N_ADDR) {
			/* read-only element pointers */
			TypeId pt = check_expr(iter, NONE);
			c = types.v[pt].kind == TY_PTR ? types.v[pt].a : T_BAD_ID;
			if (types.v[c].kind == TY_ARRAY || types.v[c].kind == TY_SLICE) kind = FK_ARRAY_PTR;
			else if (types.v[c].kind == TY_FIXED) kind = FK_FIXED_PTR;
			else if (types.v[c].kind == TY_MAP) kind = FK_MAP_PTR;
			else if (types.v[c].kind == TY_STR || types.v[c].kind == TY_STRING) { error_at(NT(iter), "a Str is not iterated: for b in s.as_bytes() for the bytes, for c in s.chars() for the code points"); kind = FK_STR; }
			else if (types.v[c].kind == TY_POOL) kind = FK_POOL;
		} else {
			write_ctx = want_mut;   /* for mut writes into a place reached through a user index */
			c = check_container_arg(iter, 0, "for");
			write_ctx = 0;
			TypeId it = node_type[iter];
			if (want_mut) {
				int isptr = types.v[it].kind == TY_PTR;
				int ok = isptr ? types.v[it].b != 0 : (is_place(iter) && writable(iter));
				if (mark == 0 && types.v[c].kind != TY_BAD) { error_at(NT(iter), isptr ? "for mut needs mut a" : "for mut needs &mut a"); ok = 1; }
				else if (mark == 1 && !isptr && types.v[c].kind != TY_BAD) { error_at(NT(iter), "mut a needs a *mut pointer: write &mut a"); ok = 1; }
				else if (mark == 2 && isptr && types.v[c].kind != TY_BAD) { error_at(NT(iter), "a is a pointer: write for mut p in mut a"); ok = 1; }
				if (!ok && types.v[c].kind != TY_BAD) {
					u32 r = place_root(iter);
					if (types.v[it].kind == TY_PTR) error_at(NT(iter), "for mut needs a *mut, this is %s", type_str(it));
					else if (r != NONE) error_at(NT(iter), "for mut writes into %s: it must be let mut", str_of(decls.v[r].name));
					else error_at(NT(iter), "for mut needs a writable container");
				}
				mutp = 1;
				if (types.v[c].kind == TY_ARRAY || types.v[c].kind == TY_SLICE) kind = FK_ARRAY_PTR;
				else if (types.v[c].kind == TY_FIXED) kind = FK_FIXED_PTR;
				else if (types.v[c].kind == TY_MAP) { kind = FK_MAP_PTR; if (nv != 2) error_at(NT(n), "for k, mut v in &mut map: keys cannot be written"); }
				else if (types.v[c].kind == TY_POOL) kind = FK_POOL_PTR;
				else if (types.v[c].kind != TY_BAD) { error_at(NT(iter), "for mut cannot write into %s", type_str(c)); c = T_BAD_ID; }
			} else {
				if (types.v[c].kind == TY_ARRAY || types.v[c].kind == TY_SLICE) kind = FK_ARRAY;
				else if (types.v[c].kind == TY_FIXED) kind = FK_FIXED;
				else if (types.v[c].kind == TY_MAP) kind = FK_MAP;
				else if (types.v[c].kind == TY_STR || types.v[c].kind == TY_STRING) { error_at(NT(iter), "a Str is not iterated: for b in s.as_bytes() for the bytes, for c in s.chars() for the code points"); kind = FK_STR; }
				else if (types.v[c].kind == TY_POOL) kind = FK_POOL;
				else if (types.v[c].kind == TY_CHANNEL) kind = FK_CHAN;
			}
		}
		/* a rejected source: the variables stay T_BAD_ID, c has no element types to read */
		int rejected = kind < 0;
		if (rejected) {
			if (types.v[c].kind == TY_BAD) {}
			else if (NK(iter) == N_ADDR && types.v[c].kind == TY_PTR && NK(NA(iter)) == N_IDENT && types.v[node_type[NA(iter)]].kind == TY_PTR)
				error_at(NT(iter), "%s is a pointer already: for x in %s copies the elements, for p in &*%s gives pointers", arg_text(NA(iter)), arg_text(NA(iter)), arg_text(NA(iter)));
			else error_at(NT(iter), "cannot iterate over %s", type_str(c));
			kind = FK_RANGE;
		}
		Type *ct = &types.v[c];
		if (rejected) {
		} else if (kind == FK_CHAN) {
			if (nv != 1) error_at(NT(n), "for over a Channel gives one variable, the message");
			vtypes[0] = ct->a;
		} else if (kind == FK_POOL || kind == FK_POOL_PTR) {
			/* every live slot in slot order: the handle and a pointer to the element */
			if (nv != 2) error_at(NT(n), "the block of each takes 2 variables");
			vtypes[0] = type_handle(ct->a); vtypes[1] = type_ptr(ct->a, kind == FK_POOL_PTR);
			mutp = kind == FK_POOL_PTR;
		} else if (kind == FK_ARRAY || kind == FK_ARRAY_PTR || kind == FK_STR || kind == FK_FIXED || kind == FK_FIXED_PTR) {
			TypeId et = kind == FK_STR ? T_U8_ID : ct->a;
			if (kind == FK_ARRAY && type_is_own(et)) error_at(NT(iter), "elements are own, use for x in &arr, for mut x in &mut arr, or free");
			TypeId vt = (kind == FK_ARRAY_PTR || kind == FK_FIXED_PTR) ? type_ptr(et, mutp) : et;
			if (nv == 2) { vtypes[0] = T_INT_ID; vtypes[1] = vt; }
			else { vtypes[0] = vt; if (nv != 1) error_at(NT(n), "for gives one or two variables here"); }
		} else {
			if (kind == FK_MAP && nv == 2 && type_is_own(ct->b)) error_at(NT(iter), "values are own, use for k, v in &map or for k, mut v in &mut map");
			vtypes[0] = ct->a;
			vtypes[1] = kind == FK_MAP_PTR ? type_ptr(ct->b, mutp) : ct->b;
			if (nv < 1 || nv > 2) error_at(NT(n), "for over a Map gives k or k, v");
		}
		cont = iter;
	}
	/* builtin loops: the body is a loop body */
	u32 drec = extra.n;
	vpush(extra, (u32)kind); vpush(extra, nv);
	for (u32 k = 0; k < nv; k++) vpush(extra, NONE);
	vpush(extra, cont);
	int own_elems = kind == FK_FREE || kind == FK_DRAIN || kind == FK_POOL_FREE;
	push_loop(own_elems ? LK_BLOCK : LK_LOOP, label, 1);
	LoopCtx *l = &loops.v[loops.n - 1];
	if (own_elems) { l->own_block = 1; l->block_breakable = 1; }
	if (kind != FK_RANGE) l->narrow_ev0 = ev0;   /* each round reads the container again */
	scope_push();
	for (u32 k = 0; k < nv && k < 4; k++) {
		u32 tk = vtoks[k] & ~MUT_BIT;
		int fl = (vtoks[k] & MUT_BIT) ? DF_MUT : vflags[k];
		u32 d = declare_local(D_LOCAL, TOKSTR(tk), vtypes[k], tk, fl);
		/* a message is copied into the current arena; anything else is as fresh as its container */
		if (kind == FK_CHAN) { if (types.v[vtypes[k]].flags & TF_HOLDS_MEM) decls.v[d].flags |= DF_FRESH; }
		else if (kind != FK_RANGE) bind_fresh(d, cont);
		extra.v[drec + 2 + k] = d;
	}
	check_block(body);
	scope_pop(NT(body));
	pop_loop(NT(n), 1);
	node_aux[n] = drec;
}

static void check_stmt(u32 n) {
	sema_tables_grow();
	switch (NK(n)) {
	case N_USE: declare_use(n, cur_mod, 0); break;
	case N_LET: check_let(n); break;
	case N_SET: check_set(n); break;
	case N_IF: check_if(n, NONE, 0); node_cfl[n] |= 4096; break;
	case N_MATCH: check_match(n, NONE, 0); node_cfl[n] |= 4096; break;
	case N_IFAS: check_ifas(n); break;
	case N_IFLET: check_iflet(n); break;
	case N_BLOCK: check_block(n); break;
	case N_LOOP: {
		push_loop(LK_LOOP, NB(n), 0);
		check_block(NA(n));
		pop_loop(NT(n), 0);
		break;
	}
	case N_WHILE: {
		u32 rec = NB(n), ev0 = narrow_ev;
		check_value(NA(n), T_BOOL_ID, MV_BORROW);
		push_loop(LK_LOOP, extra.v[rec + 1], 1);
		loops.v[loops.n - 1].narrow_ev0 = ev0;   /* the test runs again after the body */
		check_block(extra.v[rec]);
		pop_loop(NT(n), 1);
		break;
	}
	case N_FOR: check_for(n); break;
	case N_ARENA:
		arena_depth++;
		check_block(NA(n));
		arena_depth--;
		break;
	case N_BREAK: check_jump(n, 1); break;
	case N_CONTINUE: check_jump(n, 0); break;
	case N_RETURN: {
		for (u32 i = loops.n; i-- > 0;) if (loops.v[i].kind == LK_BLOCK && loops.v[i].own_block) { error_at(NT(n), "return would leave the remaining own values unconsumed"); break; }
		if (NA(n) != NONE) {
			if (fret == T_NOTHING_ID) {
				int in_block = 0;
				for (u32 i = 0; i < loops.n; i++) if (loops.v[i].kind == LK_BLOCK) in_block = 1;
				error_at(NT(n), "%s returns nothing%s", fsig ? str_of(decls.v[sigs.v[fsig_id].decl].name) : "this", in_block ? "; return in an inline block leaves the enclosing function; a block's value is its last expression" : "");
			}
			TypeId t = check_value(NA(n), fret == T_NOTHING_ID ? NONE : fret, MV_RET);
			if (types.v[t].kind == TY_SLICE) check_launder(NA(n), t, NT(NA(n)));   /* a view of read-only data would come back writable */
			check_escape(NA(n), t, 0, NT(n));
			check_stack_escape(NA(n), t, NONE, NT(n));
		} else if (fret != T_NOTHING_ID && fret != T_BAD_ID) error_at(NT(n), "return needs a value of type %s", type_str(fret));
		check_consumed_from(0, NT(n), "before return");
		reach = 0;
		break;
	}
	case N_EXPRSTMT: {
		u32 e = NA(n);
		TypeId t;
		if (NK(e) == N_IF) t = check_if(e, NONE, 0);
		else if (NK(e) == N_MATCH) t = check_match(e, NONE, 0);
		else t = check_expr(e, NONE);
		node_cfl[e] |= 4096;
		if (reach && type_is_own(t) && NK(e) != N_MARK && NK(e) != N_IF && NK(e) != N_MATCH) {
			if (is_place(e)) error_at(NT(e), "this value is not used");
			else error_at(NT(e), "result not consumed");
		}
		break;
	}
	default: error_at(NT(n), "expected a statement"); break;
	}
}

/* ======================================================================
 * Functions, statics, the program
 * ====================================================================== */

static void reset_fn_state(void) {
	locals.n = 0; scope_marks.n = 0; paths.n = 0; st.n = 0; loops.n = 0; narrows.n = 0; narrow_dead_node = NONE; narrow_call_node = NONE;
	vpush(st, 0);
	reach = 1; arena_depth = 0; suppress_use = 0; in_unsafe = 0;
}

/* lazy std: a body the parser skipped is parsed at its first check; its nodes land in this function's span */
static void ensure_body(u32 d) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 3] != NONE || (decls.v[d].flags & DF_BUILTIN) || !mods.v[decls.v[d].mod].is_std) return;
	u32 tok = extra.v[rec + 4];
	if (tok == NONE) return;
	extra.v[rec + 4] = NONE;
	u32 b = parse_lazy_body(tok);
	extra.v[rec + 3] = b;   /* extra may have moved: index again */
	sema_tables_grow();
}

/* bit i: #block parameter i is called inside a loop of the body, so a break in its block leaves that loop.
   Found at the first call, which parses a lazy std body then */
static u32 sig_block_loops(u32 sig_id) {
	if (!(sigs.v[sig_id].block_in_loop & BIL_PENDING)) return sigs.v[sig_id].block_in_loop;
	u32 d = sigs.v[sig_id].decl;
	ensure_body(d);
	Sig *s = &sigs.v[sig_id];
	u32 body = extra.v[NA(decls.v[d].node) + 3], bits = 0;
	if (body != NONE)
		for (u32 i = 0; i < s->np && i < 31; i++) if (types.v[sparams.v[s->pstart + i].type].kind == TY_BLOCK)
			if (scan_block_calls(body, sparams.v[s->pstart + i].name, 0)) bits |= 1u << i;
	sigs.v[sig_id].block_in_loop = bits;
	return bits;
}

static void check_fn(u32 d) {
	ensure_body(d);
	if (extra.v[NA(decls.v[d].node) + 3] == NONE) return;   /* no body: a #builtin fn cut short, after its parse error */
	/* decls grows while locals are declared: never keep a Decl pointer across that */
	cur_mod = decls.v[d].mod;
	fsig_id = decls.v[d].aux;
	fsig = &sigs.v[fsig_id];
	fret = fsig->ret;
	reset_fn_state();
	fsig->local_first = decls.n;
	scope_push();
	for (u32 i = 0; i < fsig->np; i++) {
		SigParam *sp = &sparams.v[fsig->pstart + i];
		TypeId pt = sp->type;
		int fl;
		if (types.v[pt].kind == TY_BLOCK) fl = 0;
		else if (type_is_own(pt)) fl = DF_MUT | DF_OWNPARAM;
		else if (types.v[pt].kind == TY_PTR) fl = 0;
		else if (sp->own) fl = DF_MUT;   /* the caller wrote own: it handed the value over */
		else fl = DF_RO;
		u32 pd = declare_local(D_PARAM, sp->name, pt, sp->tok, fl);
		sparams.v[fsig->pstart + i].decl = pd;
		fsig = &sigs.v[fsig_id];
	}
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	check_block(body);
	fsig = &sigs.v[fsig_id];
	if (reach && fret != T_NOTHING_ID && types.v[fret].kind != TY_BAD && !(types.v[fret].kind == TY_RESULT && types.v[fret].a == T_NOTHING_ID)) {   /* Nothing or E: the end is ok() */
		if (fret == T_NEVER_ID) error_at(NT(body), "%s returns Never but its end is reachable", str_of(decls.v[d].name));
		else {
			u32 last = NB(body) ? extra.v[NA(body) + NB(body) - 1] : NONE;
			if (last != NONE && NK(last) == N_EXPRSTMT && NK(NA(last)) != N_CALL && NK(NA(last)) != N_DOTCALL)
				error_at(NT(last), "missing return at the end of %s: the last expression is not returned, write return %s", str_of(decls.v[d].name), node_str(NA(last), 1, "it"));
			else error_at(NT(body), "missing return at the end of %s", str_of(decls.v[d].name));
		}
	}
	scope_pop(NT(body));
	fsig = &sigs.v[fsig_id];
	fsig->local_end = decls.n;
	fsig = NULL;
}

static TypeId static_type(u32 d) {
	Decl *dd = &decls.v[d];
	if (dd->flags & DF_CHECKED) return dd->type;
	if (dd->flags & DF_BUSY) { error_at(dd->tok, "global %s depends on itself", str_of(dd->name)); return T_BAD_ID; }
	decls.v[d].flags |= DF_BUSY;
	u32 save_mod = cur_mod; int save_reach = reach; Sig *save_sig = fsig; TypeId save_ret = fret;
	u32 save_locals = locals.n, save_floor = use_floor;
	use_floor = locals.n;   /* the interrupted function's block uses don't reach the initializer */
	cur_mod = dd->mod; reach = 1; fsig = NULL; fret = T_NOTHING_ID;
	u32 n = dd->node, first = nodes.n;   /* the nodes checking it makes are its too (prune_fns) */
	TypeId dt = NB(n) != NONE ? resolve_type(NB(n)) : NONE;
	TypeId t = check_value(NA(n), dt, MV_MOVE);
	dd = &decls.v[d];   /* checking the initializer may have grown decls */
	if (dt == NONE) { dt = decay(t); if (dt != t) coerce(NA(n), t, dt, dd->tok); }
	if (type_is_own(dt)) error_at(dd->tok, "a global cannot be own: nothing could consume it");
	if (types.v[dt].kind == TY_NONE_LIT) { error_at(dd->tok, "cannot infer the type of none"); dt = T_BAD_ID; }
	cur_mod = save_mod; reach = save_reach; fsig = save_sig; fret = save_ret; locals.n = save_locals; use_floor = save_floor;
	decls.v[d].type = dt;
	decls.v[d].flags = (u16)((decls.v[d].flags & ~DF_BUSY) | DF_CHECKED);
	if (nodes.n > first) push_span(d, first, nodes.n);
	vpush(static_order, d);
	return dt;
}

/* does the body call #block parameter `name` inside a loop? syntactic */
static int scan_block_calls(u32 n, StrId name, int depth) {
	if (n == NONE) return 0;
	switch (NK(n)) {
	case N_BLOCK: { int r = 0; for (u32 i = 0; i < NB(n); i++) r |= scan_block_calls(extra.v[NA(n) + i], name, depth); return r; }
	case N_EXPRSTMT: return scan_block_calls(NA(n), name, depth);
	case N_LET: return scan_block_calls(NA(n), name, depth);
	case N_SET: return scan_block_calls(NB(n), name, depth);
	case N_RETURN: return scan_block_calls(NA(n), name, depth);
	case N_IF: return scan_block_calls(extra.v[NB(n)], name, depth) | scan_block_calls(extra.v[NB(n) + 1], name, depth);
	case N_IFLET: return scan_block_calls(extra.v[NA(n) + 1], name, depth) | scan_block_calls(extra.v[NA(n) + 2], name, depth);
	case N_IFAS: return scan_block_calls(extra.v[NB(n) + 1], name, depth) | scan_block_calls(extra.v[NB(n) + 2], name, depth);
	case N_MATCH: { int r = 0; u32 c = extra.v[NB(n) + 1]; for (u32 i = 0; i < c; i++) r |= scan_block_calls(NA(extra.v[NB(n) + 2 + i]), name, depth); return r; }
	case N_LOOP: return scan_block_calls(NA(n), name, depth + 1);
	case N_WHILE: return scan_block_calls(extra.v[NB(n)], name, depth + 1);
	case N_FOR: { u32 nv = extra.v[NA(n)]; return scan_block_calls(extra.v[NA(n) + 2 + nv], name, depth + 1); }
	case N_ARENA: return scan_block_calls(NA(n), name, depth);
	case N_CALL:
		if (NK(NA(n)) == N_IDENT && NA(NA(n)) == name) return depth > 0;
		return 0;
	}
	return 0;
}

/* does the first parameter of builtin declaration d name the nominal type of t (Array, Map, Str, String, Pool, Handle)? */
static int first_param_is(u32 d, TypeId t) {
	u32 rec = NA(decls.v[d].node);
	if (extra.v[rec + 1] == 0) return 0;
	u32 pn = NA(extra.v[extra.v[rec]]);
	while (NK(pn) == N_TY_PTR) pn = NA(pn);
	if (NK(pn) != N_TY_NAME) return 0;
	const char *want = str_of(extra.v[NB(pn) + 1]);
	switch (types.v[t].kind) {
	case TY_ARRAY: return !strcmp(want, "Array") || !strcmp(want, "Slice");   /* the reading functions take *[T] */
	case TY_SLICE: return !strcmp(want, "Slice");
	case TY_MAP: return !strcmp(want, "Map");
	case TY_STR: return !strcmp(want, "Str");
	case TY_STRING: return !strcmp(want, "String");
	case TY_POOL: return !strcmp(want, "Pool");
	case TY_HANDLE: return !strcmp(want, "Handle");
	case TY_THREAD: return !strcmp(want, "Thread");
	case TY_CHANNEL: return !strcmp(want, "Channel");
	}
	return 0;
}

/* The std declaration a call of a builtin stands for: among the #builtin fns of its builtin id, the one whose
   first parameter is the type of the call's first argument (len on a Map is std/map.pmr's, on a String
   std/string.pmr's), else the first one declared. Kept for documentation and jump to definition, so it is
   worked out on demand rather than stored per call. */
u32 builtin_decl_of_call(u32 call) {
	if (!(node_cfl[call] & C_BUILTIN) || (NK(call) != N_CALL && NK(call) != N_DOTCALL)) return NONE;
	u32 bi = node_ref[call], rec = node_aux[call];
	TypeId t0 = NONE;
	if (rec != NONE && extra.v[rec] > 0) {
		t0 = node_type[extra.v[rec + 1]];
		if (t0 != NONE && types.v[t0].kind == TY_PTR) t0 = types.v[t0].a;
	}
	u32 best = NONE;
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_BUILTIN) || decls.v[d].aux2 != bi) continue;
		if (t0 != NONE && first_param_is(d, t0)) return d;
		if (best == NONE) best = d;
	}
	return best;
}

/* POMAR_DECL_MAP=1: lists every call of a builtin with the std declaration it stands for */
static void print_decl_map(void) {
	for (u32 n = 0; n < nodes.n; n++) {
		u32 d = builtin_decl_of_call(n);
		if (d == NONE) continue;
		u32 l1, c1, l2, c2;
		tok_pos(NT(n), &l1, &c1); tok_pos(decls.v[d].tok, &l2, &c2);
		fprintf(stderr, "%s:%u:%u: %s -> %s:%u\n", mods.v[toks.v[NT(n)].mod].path, l1, c1, str_of(decls.v[d].name), mods.v[toks.v[decls.v[d].tok].mod].path, l2);
	}
}

/* POMAR_RESOLVE_DECLS=1: resolves every #builtin fn signature, so a typo in a std declaration shows up as an error.
   Generic declarations are never instantiated, so nothing else would read them. */
static void lint_builtin_decls(void) {
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_BUILTIN)) continue;
		u32 n = decls.v[d].node, rec = NA(n);
		TEnv save = tenv; u32 save_mod = cur_mod;
		cur_mod = decls.v[d].mod;
		TypeId ph[16];
		if (decls.v[d].flags & DF_GENERIC) { placeholders(d, ph); tenv_set(decl_tparams(d, NULL), ph); } else tenv.n = 0;
		for (u32 i = 0; i < extra.v[rec + 1]; i++) resolve_type(NA(extra.v[extra.v[rec] + i]));
		if (extra.v[rec + 2] != NONE) resolve_type(extra.v[rec + 2]);
		tenv = save; cur_mod = save_mod;
	}
}

/* a test is a top-level fn test_<name>() in a _test file: no parameters, no result or Nothing or E */
static void collect_tests(u32 nd) {
	for (u32 d = 0; d < nd; d++) {
		Decl *dd = &decls.v[d];
		if (dd->kind != D_FN || !mods.v[toks.v[dd->tok].mod].is_test) continue;
		const char *nm = str_of(dd->name);
		if (strncmp(nm, "test_", 5)) continue;
		if (dd->flags & DF_GENERIC) { error_at(dd->tok, "test function %s can't be generic", nm); continue; }
		Sig *s = &sigs.v[dd->aux];
		int res = types.v[s->ret].kind == TY_RESULT && types.v[s->ret].a == T_NOTHING_ID;
		if (s->np || (s->ret != T_NOTHING_ID && !res)) { error_at(dd->tok, "test function %s must have no parameters and no result, or the result Nothing or an error", nm); continue; }
		vpush(test_decls, d);
	}
}

/* ---- the functions the program reaches ----
   Only the functions main (or the tests) can reach are generated: an import costs what it is used for.
   A function's nodes are the ones parsed for it, after the module's previous declaration, and the ones
   made while it was checked; every call and every fn value is a node whose node_ref is the fn. A node
   no function owns (a static's initializer, a default argument) counts as reached. The code generator
   calls this first; pomar check never does. POMAR_KEEP_ALL=1 generates everything. */
typedef struct { u32 d, lo, hi; } NodeSpan;
static VEC(NodeSpan) fn_spans;
static void push_span(u32 d, u32 lo, u32 hi) { NodeSpan sp = {d, lo, hi}; vpush(fn_spans, sp); }

/* A block argument to an inline function, or (hi = 0) a #block parameter lo passed on to one. A block
   whose parameter only a dead arm runs is dead too, so log({ dump() }) reaches no dump in --release. */
typedef struct { u32 callee, param, lo, hi; } BlockArg;
typedef VEC(BlockArg) BlockArgs;

/* the block arguments of the inline calls. The parser makes a node after its children and siblings one
   after another, so a block's parsed nodes are the ones after the last sibling made before it. Nodes
   checking the block made are not counted: what they reach stays. */
static void find_block_args(BlockArgs *out, u32 nn, u32 nd) {
	for (u32 n = 0; n < nn; n++) {
		if (!(node_cfl[n] & C_INLINE) || node_ref[n] >= nd || decls.v[node_ref[n]].kind != D_FN) continue;
		u32 d = node_ref[n];
		Sig *s = &sigs.v[decls.v[d].aux];
		u32 rec = node_aux[n], np = s->np > 64 ? 64 : s->np;
		if (rec >= extra.n || rec + np > extra.n) continue;
		const u32 *res = &extra.v[rec];
		for (u32 j = 0; j < np; j++) {
			u32 a = res[j];
			if (a >= n || types.v[sparams.v[s->pstart + j].type].kind != TY_BLOCK) continue;
			if (NK(a) == N_IDENT) { BlockArg b = {d, j, a, 0}; vpush(*out, b); continue; }
			if (NK(a) != N_BLOCKEXPR) continue;
			u32 lo = NA(n) < a ? NA(n) + 1 : 0;
			for (u32 k = 0; k < np; k++) if (res[k] < a && res[k] + 1 > lo && res[k] != sparams.v[s->pstart + k].def) lo = res[k] + 1;
			if (lo) { BlockArg b = {d, j, lo, a + 1}; vpush(*out, b); }
		}
	}
}

/* the parameter decl a block argument binds, or NONE when it is not known */
static u32 block_param_decl(const BlockArg *b, u32 nd) {
	if (b->callee >= nd || decls.v[b->callee].kind != D_FN || (decls.v[b->callee].flags & (DF_BUILTIN | DF_GENERIC)) || !(decls.v[b->callee].flags & DF_INLINE)) return NONE;
	u32 pd = sparams.v[sigs.v[decls.v[b->callee].aux].pstart + b->param].decl;
	return pd < nd && decls.v[pd].kind == D_PARAM ? pd : NONE;
}

static COLD void kill_dead_blocks(u8 *dead, u32 nn, u32 nd) {
	/* a block argument is dead when its parameter is named only in dead nodes; that kills more, so repeat.
	   A parameter passed on to another inline function counts as named when that function's parameter does. */
	BlockArgs block_args = {0};
	find_block_args(&block_args, nn, nd);
	for (int more = block_args.n > 0; more; ) {
		more = 0;
		u8 *named = xcalloc(nd + 1);
		for (u32 i = 0; i < block_args.n; i++) if (!block_args.v[i].hi) dead[block_args.v[i].lo] |= 2;
		for (u32 k = 0; k < nn; k++) if (!dead[k] && node_ref[k] < nd && decls.v[node_ref[k]].kind == D_PARAM) named[node_ref[k]] = 1;
		for (int grew = 1; grew; ) {
			grew = 0;
			for (u32 i = 0; i < block_args.n; i++) {
				BlockArg *b = &block_args.v[i];
				if (b->hi || (dead[b->lo] & 1)) continue;
				u32 pd = block_param_decl(b, nd), bd = node_ref[b->lo];
				if (bd < nd && !named[bd] && (pd == NONE || named[pd])) { named[bd] = 1; grew = 1; }
			}
		}
		for (u32 i = 0; i < block_args.n; i++) if (!block_args.v[i].hi) dead[block_args.v[i].lo] &= 1;
		for (u32 i = 0; i < block_args.n; i++) {
			BlockArg *b = &block_args.v[i];
			if (!b->hi || dead[b->hi - 1]) continue;
			u32 pd = block_param_decl(b, nd);
			if (pd == NONE || named[pd]) continue;
			memset(dead + b->lo, 1, b->hi - b->lo);
			more = 1;
		}
		free(named);
	}
	free(block_args.v);
}

/* the nodes no function is reached from: the dead arms, and the blocks only they run */
static COLD u8 *dead_mask(u32 nn, u32 nd) {
	u8 *dead = xcalloc(nn + 1);
	for (u32 i = 0; i + 1 < dead_nodes.n; i += 2) if (dead_nodes.v[i] < dead_nodes.v[i + 1] && dead_nodes.v[i + 1] <= nn) memset(dead + dead_nodes.v[i], 1, dead_nodes.v[i + 1] - dead_nodes.v[i]);
	kill_dead_blocks(dead, nn, nd);
	return dead;
}

/* a print reaches an op_fmt, or a default printer and through it the ops of its parts */
static void reach_op(u32 d, u8 *live, VecU32 *work) {
	if (d != NONE && (d & PR_DEF) && !(d & (PR_BI | PR_NAME))) {
		u32 k = d & ~PR_DEF;
		if (deffmt_live[k]) return;
		deffmt_live[k] = 1;
		u32 first = deffmt_first.v[k], n = deffmt_nparts(deffmt_types.v[k]);
		for (u32 i = 0; i < n; i++) reach_op(deffmt_ops.v[first + i], live, work);
		return;
	}
	if (d < decls.n && !live[d] && decls.v[d].kind == D_FN) { live[d] = 1; vpush(*work, d); }
}

/* a print call reaches the op_fmt of each of its values */
static void reach_print(u32 k, u32 bi, u8 *live, VecU32 *work) {
	if (bi == BI_ASSERT) {   /* the op_fmt of each part its failure shows, see assert_record */
		u32 rec = node_aux[k], a = rec + 1 + extra.v[rec], nc = extra.v[a + 1];
		for (u32 i = 0; i < nc; i++) reach_op(extra.v[a + 2 + 4 * i + 1], live, work);
		return;
	}
	if (bi != BI_PRINT && bi != BI_PRINTLN && bi != BI_EPRINTLN && bi != BI_FMT && bi != BI_PANIC && bi != BI_WRITE) return;
	u32 rec = node_aux[k], cn = extra.v[rec];
	for (u32 i = 0; i < cn; i++) reach_op(extra.v[rec + 1 + cn + i], live, work);
}

typedef struct { u32 lo, hi, next; } Iv;   /* a function's node interval, in a list per function */

/* is the place p in the current frame: a local, a parameter, a temporary, or a part of one */
static int frame_place(u32 p) {
	for (;;) switch (NK(p)) {
	case N_IDENT: {
		if (node_cfl[p] & (C_BUILTIN | C_FNADDR)) return 0;
		u32 r = node_ref[p];
		return r >= decls.n || decls.v[r].kind == D_LOCAL || decls.v[r].kind == D_PARAM || decls.v[r].kind == D_BLOCKPARAM;
	}
	case N_QUAL: case N_DEREF: return 0;
	case N_FIELDX: if (node_cfl[p] & (C_AUTODEREF | C_NARROW_PTR)) return 0; p = NA(p); break;
	case N_INDEX: if ((node_cfl[p] & C_USERIDX) || types.v[node_type[NA(p)]].kind != TY_FIXED) return 0; p = NA(p); break;
	case N_MARK: case N_NAMED: case N_UNSAFE: p = NA(p); break;
	default: return 1;
	}
}

/* in(dest) gives a local the depth of the deepest block whose recorded stack pointer is above it. A
   function the C compiler inlines into a block's opener has its locals above that pointer, one block too
   far out, so in(&local) would allocate there and keep it too long. So a function that takes the address
   of a local of its own and may reach an in(...) while it runs is not inlined. An inline function's
   locals are its caller's, so the caller is the one marked. */
/* an edge to a function the compiler calls itself; a default printer k is node nd + k of the graph */
static void op_edge(VecU32 *edges, u32 from, u32 d, u32 nd) {
	if (d == NONE) return;
	if ((d & PR_DEF) && !(d & (PR_BI | PR_NAME))) { vpush(*edges, from); vpush(*edges, nd + (d & ~PR_DEF)); vpush(*edges, 0); return; }
	if (d < nd && decls.v[d].kind == D_FN) { vpush(*edges, from); vpush(*edges, d); vpush(*edges, (decls.v[d].flags & DF_INLINE) ? 1 : 0); }
}
/* the op_fmt each value of a print reaches, and the op_cmp a sort orders by: see reach_print */
static void implicit_edges(VecU32 *edges, u32 from, u32 k, u32 nd) {
	u32 bi = node_ref[k];
	if (bi == BI_ASSERT) {
		u32 rec = node_aux[k], a = rec + 1 + extra.v[rec], nc = extra.v[a + 1];
		for (u32 i = 0; i < nc; i++) op_edge(edges, from, extra.v[a + 2 + 4 * i + 1], nd);
	} else if (bi == BI_PRINT || bi == BI_PRINTLN || bi == BI_EPRINTLN || bi == BI_FMT || bi == BI_PANIC || bi == BI_WRITE) {
		u32 rec = node_aux[k], cn = extra.v[rec];
		for (u32 i = 0; i < cn; i++) op_edge(edges, from, extra.v[rec + 1 + cn + i], nd);
	} else if (bi == BI_SORT) {
		for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) if (sort_cmps.v[i] == k) op_edge(edges, from, sort_cmps.v[i + 1], nd);
	}
}
static void stack_locals_in(u32 nd, const u8 *live, const u8 *dead, const u32 *iv_head, const Iv *ivs) {
	u32 ng = nd + deffmt_types.n;
	u8 *addr = xcalloc(ng + 1), *in = xcalloc(ng + 1);
	VecU32 edges = {0};   /* caller, callee, 1 for an inline callee */
	for (u32 k = 0; k < deffmt_types.n; k++) {
		u32 first = deffmt_first.v[k], n = deffmt_nparts(deffmt_types.v[k]);
		for (u32 i = 0; i < n; i++) op_edge(&edges, nd + k, deffmt_ops.v[first + i], nd);
	}
	for (u32 d = 0; d < nd; d++) {
		if (!live[d] || decls.v[d].kind != D_FN) continue;
		for (u32 j = iv_head[d]; j; j = ivs[j - 1].next)
			for (u32 k = ivs[j - 1].lo; k < ivs[j - 1].hi; k++) {
				if (dead && dead[k]) continue;
				if (NK(k) == N_IN) in[d] = 1;
				else if (NK(k) == N_ADDR) { if ((node_cfl[k] & C_TEMP) || frame_place(NA(k))) addr[d] = 1; }
				if ((node_cfl[k] & C_ADDR) && ((node_cfl[k] & C_TEMP) || frame_place(k))) addr[d] = 1;
				if (NK(k) != N_CALL && NK(k) != N_DOTCALL) continue;
				if (node_cfl[k] & C_FNCALL) { in[d] = 1; continue; }   /* an unknown callee may */
				u32 r = node_ref[k];
				if (node_cfl[k] & C_BUILTIN) { implicit_edges(&edges, d, k, nd); continue; }
				if (r >= nd || decls.v[r].kind != D_FN) continue;
				vpush(edges, d); vpush(edges, r); vpush(edges, (node_cfl[k] & C_INLINE) ? 1 : 0);
			}
	}
	for (int more = 1; more; ) {
		more = 0;
		for (u32 e = 0; e + 2 < edges.n; e += 3) {
			u32 a = edges.v[e], b = edges.v[e + 1];
			if (in[b] && !in[a]) { in[a] = 1; more = 1; }
			if (edges.v[e + 2] && addr[b] && !addr[a]) { addr[a] = 1; more = 1; }
		}
	}
	free(fn_noinline); fn_noinline = xcalloc(nd + 1);
	for (u32 d = 0; d < nd; d++) fn_noinline[d] = addr[d] && in[d] && !(decls.v[d].flags & DF_INLINE);
	free(addr); free(in); free(edges.v);
}

void prune_fns(void) {
	free(deffmt_live); deffmt_live = xcalloc(deffmt_types.n + 1);
	u32 nn = nodes.n, nd = decls.n;
	/* each function's node intervals, as a list per decl: iv_head[d] is 1 + its first, 0 for none */
	VEC(Iv) ivs = {0};
	u32 *iv_head = xcalloc(sizeof(u32) * (nd + 1));
	u8 *owned = xcalloc(nn + 1);
	#define ADD_IV(d_, lo_, hi_) do { Iv iv_ = {(lo_), (hi_), iv_head[d_]}; vpush(ivs, iv_); iv_head[d_] = ivs.n; \
		memset(owned + iv_.lo, 1, iv_.hi - iv_.lo); } while (0)
	/* parsed functions: modules are parsed one after another, a fn node comes after its body, and the
	   fn decls were made in the order of the items, so the two walk together */
	u32 fd = 0, lo = 0;
	for (u32 m = 0; m < mods.n; m++) {
		u32 root = mods.v[m].root;
		if (root == NONE || root >= nn) continue;
		for (u32 i = 0; i < NB(root); i++) {
			u32 it = extra.v[NA(root) + i];
			if (it >= nn || it < lo) continue;
			while (fd < nd && (decls.v[fd].kind != D_FN || (decls.v[fd].flags & DF_INSTANCE) || decls.v[fd].node < it)) fd++;
			if (fd < nd && decls.v[fd].node == it) ADD_IV(fd, lo, it + 1);
			/* a global's initializer the same way: reached below, in init order */
			if (NK(it) == N_STATIC && node_ref[it] < nd && decls.v[node_ref[it]].kind == D_STATIC) ADD_IV(node_ref[it], lo, it + 1);
			lo = it + 1;
		}
		lo = root + 1;
	}
	/* instances, and the nodes checking each function or initializer made */
	for (u32 i = 0; i < fn_spans.n; i++) if (fn_spans.v[i].hi > fn_spans.v[i].lo && fn_spans.v[i].hi <= nn) ADD_IV(fn_spans.v[i].d, fn_spans.v[i].lo, fn_spans.v[i].hi);
	#undef ADD_IV
	u8 *live = xcalloc(nd + 1);
	VecU32 work = {0};
	/* the arms a build constant rules out reach nothing */
	u8 *dead = dead_nodes.n ? dead_mask(nn, nd) : NULL;
	#define REACH(k_) do { u32 r_ = node_ref[k_]; \
		if (node_cfl[k_] & C_BUILTIN) { if ((NK(k_) == N_CALL || NK(k_) == N_DOTCALL) && !(dead && dead[k_])) reach_print(k_, r_, live, &work); } \
		else if (r_ < nd && !live[r_] && decls.v[r_].kind == D_FN && !(dead && dead[k_])) { live[r_] = 1; vpush(work, r_); } } while (0)
	/* The initializers first, in init order (imports first, then the checker's order): a function is
	   reached at the earliest point it can run. A global it reads that is initialised later is in
	   danger, so a debug build checks its reads (static_guard). Modules sort by init order, globals by
	   static_order within: a counting sort gives that order, and a global's place in it. */
	free(static_guard); static_guard = xcalloc(nd + 1);
	u32 ns = static_order.n;
	if (ns) {
	u32 *mpos = xcalloc(sizeof(u32) * (mods.n + 1)), *cnt = xcalloc(sizeof(u32) * (mods.n + 2)), *by_init = xcalloc(sizeof(u32) * (ns + 1)), *gpos = xcalloc(sizeof(u32) * (nd + 1));
	for (u32 m = 0; m < module_init_order.n; m++) mpos[module_init_order.v[m]] = m;
	for (u32 i = 0; i < ns; i++) cnt[mpos[decls.v[static_order.v[i]].mod] + 1]++;
	for (u32 m = 0; m < mods.n; m++) cnt[m + 1] += cnt[m];
	for (u32 i = 0; i < ns; i++) { u32 d = static_order.v[i]; by_init[cnt[mpos[decls.v[d].mod]]++] = d; }
	for (u32 i = 0; i < ns; i++) gpos[by_init[i]] = i;
	for (u32 i = 0; i < ns; i++) {
		u32 d = by_init[i];
		for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
			for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) REACH(k);
		while (work.n) {
			u32 f = work.v[--work.n];
			for (u32 j = iv_head[f]; j; j = ivs.v[j - 1].next)
				for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) {
					u32 r = node_ref[k];
					if ((NK(k) == N_IDENT || NK(k) == N_QUAL) && !(node_cfl[k] & C_BUILTIN) && r < nd && decls.v[r].kind == D_STATIC && gpos[r] > i) static_guard[r] = 1;
					REACH(k);
				}
		}
	}
	free(mpos); free(cnt); free(by_init); free(gpos);
	}
	/* then the rest: nodes outside any function or initializer, main and the tests */
	for (u32 k = 0; k < nn; k++) if (!owned[k]) REACH(k);
	if (main_decl != NONE && !live[main_decl]) { live[main_decl] = 1; vpush(work, main_decl); }
	if (main_err_op != NONE) reach_op(main_err_op, live, &work);   /* the entry prints main's error */
	for (u32 i = 0; i < test_decls.n; i++) if (!live[test_decls.v[i]]) { live[test_decls.v[i]] = 1; vpush(work, test_decls.v[i]); }
	/* an op_cmp a sort orders by is called by the sort's code, which no node refers to */
	for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) { u32 d = sort_cmps.v[i + 1]; if (!live[d]) { live[d] = 1; vpush(work, d); } }
	while (work.n) {
		u32 d = work.v[--work.n];
		for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
			for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) REACH(k);
	}
	#undef REACH
	for (u32 d = 0; d < nd && d < fn_used_n; d++)
		if (live[d] && !fn_checked[d] && !fn_used[d] && decls.v[d].kind == D_FN && mods.v[decls.v[d].mod].is_std && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN | DF_INSTANCE)))
			error_at(decls.v[d].tok, "compiler bug: %s is reached but its body was never checked (lazy std)", str_of(decls.v[d].name));
	u32 o = 0;
	for (u32 i = 0; i < fn_order.n; i++) if (live[fn_order.v[i]]) fn_order.v[o++] = fn_order.v[i];
	fn_order.n = o;
	/* std globals nothing live reads (unicode's tables in a program that never asks) are not emitted. One whose
	   initializer calls a function stays: that call already made its callee live above. */
	free(static_dead); static_dead = xcalloc(nd + 1);
	{
		u8 *gl = xcalloc(nd + 1);
		VecU32 gw = {0};
		for (u32 i = 0; i < static_order.n; i++) {
			u32 d = static_order.v[i], keep = !mods.v[decls.v[d].mod].is_std;
			for (u32 j = iv_head[d]; j && !keep; j = ivs.v[j - 1].next)
				for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) { u32 r = node_ref[k]; if (!(node_cfl[k] & C_BUILTIN) && r < nd && decls.v[r].kind == D_FN) { keep = 1; break; } }
			if (keep && !gl[d]) { gl[d] = 1; vpush(gw, d); }
		}
		for (u32 d = 0; d < nd; d++) if (live[d] && decls.v[d].kind == D_FN && !gl[d]) { gl[d] = 1; vpush(gw, d); }
		for (u32 k = 0; k < nn; k++) if (!owned[k]) { u32 r = node_ref[k]; if (!(node_cfl[k] & C_BUILTIN) && r < nd && decls.v[r].kind == D_STATIC && !gl[r]) { gl[r] = 1; vpush(gw, r); } }
		while (gw.n) {
			u32 d = gw.v[--gw.n];
			for (u32 j = iv_head[d]; j; j = ivs.v[j - 1].next)
				for (u32 k = ivs.v[j - 1].lo; k < ivs.v[j - 1].hi; k++) {
					u32 r = node_ref[k];
					if (!(node_cfl[k] & C_BUILTIN) && r < nd && decls.v[r].kind == D_STATIC && !gl[r]) { gl[r] = 1; vpush(gw, r); }
				}
		}
		u32 so = 0;
		for (u32 i = 0; i < static_order.n; i++) { u32 d = static_order.v[i]; if (gl[d]) static_order.v[so++] = d; else static_dead[d] = 1; }
		static_order.n = so;
		free(gl); free(gw.v);
	}
	stack_locals_in(nd, live, dead, iv_head, ivs.v);
	free(ivs.v); free(iv_head); free(owned); free(live); free(work.v); free(dead);
}

void check_program(void) {
	sema_tables_grow();
	S_Maybe = intern_c("Maybe"); S_Str = intern_c("Str"); S_String = intern_c("String"); S_Array = intern_c("Array"); S_Slice = intern_c("Slice"); S_Map = intern_c("Map");
	S_Result = intern_c("Result"); S_Nothing = intern_c("Nothing"); S_Never = intern_c("Never"); S_SourceLoc = intern_c("SourceLoc");
	S_value = intern_c("value"); S_none = intern_c("none"); S_main = intern_c("main"); S_ptr = intern_c("ptr");
	S_len = intern_c("len"); S_cap = intern_c("cap"); S_file = intern_c("file"); S_line = intern_c("line");
	S_str = intern_c("str"); S_array = intern_c("array"); S_map = intern_c("map"); S_string = intern_c("string"); S_core = intern_c("core");
	S_op_from_json = intern_c("op_from_json"); S_op_to_json = intern_c("op_to_json");
	for (int b = 1; b < BI_COUNT; b++) bi_ids[b] = intern_c(bi_names[b]);
	bi_mem_ns = intern_c("mem");
	mod_has_use = xcalloc(mods.n + 1);
	for (u32 m = 0; m < mods.n; m++) collect_module(m);
	for (u32 i = 0; i < pending_uses.n; i++) { u32 n = pending_uses.v[i]; cur_mod = mods.v[toks.v[NT(n)].mod].unit; declare_use(n, cur_mod, 1); }
	u32 nd = decls.n;
	filling_types = 1;
	error_hook = inst_error_note;   /* an error inside an instance gets a note naming it; inst_ctx is NONE elsewhere */
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC) && NK(decls.v[d].node) != N_ERRSET) resolve_type_decl(d);
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC) && NK(decls.v[d].node) == N_ERRSET) resolve_type_decl(d);
	filling_types = 0;
	for (u32 i = 0; i < own_checks.n; i++) check_not_own(own_checks.v[i].t, own_checks.v[i].tok, own_checks.v[i].map_key);
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_TYPE && !(decls.v[d].flags & DF_GENERIC)) { cur_mod = decls.v[d].mod; type_layout(decls.v[d].type, decls.v[d].tok); }
	resolve_sigs();
	/* lazy std, before anything checks a body: the defaults and the initializers refer to functions too */
	int lazy = !test_build && check_need_main && !getenv("POMAR_CHECK_ALL");
	free(fn_used); free(fn_checked); fn_used = xcalloc(nd + 1); fn_checked = xcalloc(nd + 1); fn_used_n = nd;
	if (test_build) collect_tests(nd);
	if (getenv("POMAR_RESOLVE_DECLS")) lint_builtin_decls();
	/* defaults, checked once in an empty function */
	for (u32 s = 0; s < sigs.n; s++) for (u32 i = 0; i < sigs.v[s].np; i++) {
		SigParam *sp = &sparams.v[sigs.v[s].pstart + i];
		if (sp->def == NONE) continue;
		cur_mod = decls.v[sigs.v[s].decl].mod;
		reset_fn_state(); fsig = NULL; fret = T_NOTHING_ID;
		check_value(sp->def, sp->type, MV_BORROW);
	}
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_STATIC) { reset_fn_state(); static_type(d); }
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && (decls.v[d].flags & DF_INLINE) && !(decls.v[d].flags & DF_GENERIC)) {
		sigs.v[decls.v[d].aux].block_in_loop = BIL_PENDING;
	}
	#define LAZY_STD(d_) (lazy && mods.v[decls.v[d_].mod].is_std)
	for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN)) && !LAZY_STD(d)) {
		u32 first = nodes.n;
		check_fn(d);
		push_span(d, first, nodes.n);
		if (!(decls.v[d].flags & DF_INLINE)) vpush(fn_order, d);
	}
	/* the std functions something refers to, and the instances the program uses, including ones those make:
	   each round can refer to more, so until nothing new */
	u32 inst_i = 0;
	for (int progress = 1; progress; ) {
	progress = 0;
	if (lazy) for (u32 d = 0; d < nd; d++) if (decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN)) && LAZY_STD(d) && fn_used[d] && !fn_checked[d]) {
		fn_checked[d] = 1; progress = 1;
		u32 first = nodes.n;
		check_fn(d);
		push_span(d, first, nodes.n);
		if (!(decls.v[d].flags & DF_INLINE)) vpush(fn_order, d);
	}
	for (u32 i = inst_i; i < pending_insts.n; i++, inst_i++) {
		progress = 1;
		u32 d2 = pending_insts.v[i];
		Inst *fi = NULL;
		for (u32 k = 0; k < fn_insts.n; k++) if (fn_insts.v[k].result == d2) { fi = &fn_insts.v[k]; break; }
		if (fi) {
			u32 idx = (u32)(fi - fn_insts.v);
			tenv_set(decl_tparams(fi->decl, NULL), fi->args);
			inst_ctx = idx; inst_ctx_type = 0;
			err_site = fi->site;
		} else {   /* a generated JSON conversion already has concrete types */
			tenv.n = 0; inst_ctx = NONE;
			err_site = decls.v[d2].tok;
		}
		u32 first = nodes.n;
		check_fn(d2);
		push_span(d2, first, nodes.n);
		inst_ctx = NONE;
		err_site = NONE;
		tenv.n = 0;
		if (!(decls.v[d2].flags & DF_INLINE)) vpush(fn_order, d2);
	}
	}
	#undef LAZY_STD
	error_hook = NULL;
	if (case_checks.n) check_case_cover();
	/* inline functions may not reach themselves; one that calls no inline function is in no cycle */
	u8 *calls_inline = xcalloc(nd + 1);
	for (u32 e = 0; e + 2 < inline_edges.n; e += 3) if (inline_edges.v[e] < nd) calls_inline[inline_edges.v[e]] = 1;
	for (u32 d = 0; d < nd && inline_edges.n; d++) {
		if (!calls_inline[d] || decls.v[d].kind != D_FN || !(decls.v[d].flags & DF_INLINE)) continue;
		u8 *seen = xcalloc(nd);
		VecU32 stack = {0};
		vpush(stack, d);
		int cyc = 0; u32 at_tok = NONE;
		while (stack.n && !cyc) {
			u32 x = stack.v[--stack.n];
			for (u32 e = 0; e + 2 < inline_edges.n; e += 3) {
				if (inline_edges.v[e] != x) continue;
				u32 y = inline_edges.v[e + 1];
				if (y == d) { cyc = 1; at_tok = inline_edges.v[e + 2]; break; }
				if (!seen[y]) { seen[y] = 1; vpush(stack, y); }
			}
		}
		if (cyc) error_at(at_tok, "inline function %s calls itself", str_of(decls.v[d].name));
		free(seen); free(stack.v);
	}
	free(calls_inline);
	if (getenv("POMAR_DECL_MAP")) print_decl_map();
	if (test_build || !check_need_main) return;   /* the test entry replaces main; the library checks any file */
	if (main_decl == NONE) error_at(NONE, "the main module has no fn main()");
	else {
		Sig *s = &sigs.v[decls.v[main_decl].aux];
		int res = types.v[s->ret].kind == TY_RESULT && types.v[s->ret].a == T_NOTHING_ID;   /* Nothing or E: an err prints and exits 1 */
		if (s->np || (s->ret != T_NOTHING_ID && s->ret != T_INT_ID && !res)) error_at(decls.v[main_decl].tok, "main takes no parameters and returns nothing, int or Nothing or E");
		else if (res) { print_init(); main_err_op = fmt_decl_for(types.v[s->ret].b, decls.v[main_decl].tok); }
	}
}

/* if x == { } with no else: the cases must list every value, true and false, or every variant of an enum without
   payloads; else the else is needed. Entries whose call was never checked (an unused std function) are skipped */
static COLD void check_case_cover(void) {
	for (u32 e = 0; e + 3 < case_checks.n; e += 4) {
		u32 call = case_checks.v[e], ref = case_checks.v[e + 1], rec = case_checks.v[e + 2], ncase = case_checks.v[e + 3];
		if (call >= nodes.n || !(node_cfl[call] & 4096)) continue;
		TypeId t = node_type[ref];
		if (t == NONE || t >= types.n) continue;
		if (types.v[t].kind == TY_PTR) t = types.v[t].a;
		if (types.v[t].kind == TY_BAD) continue;
		u32 nv = t == T_BOOL_ID ? 2 : types.v[t].kind == TY_UNION && (types.v[t].flags & TF_ENUMLIKE) ? types.v[t].count : 0;
		u32 iftok = NT(call);
		if (!nv) { error_at(iftok, "if x == { } needs an else case, last: else { }; only true and false, or every variant of an enum, need none"); continue; }
		u8 got[256] = {0};
		for (u32 i = 0, at = rec; i < ncase; i++) {
			u32 np = extra.v[at++];
			for (u32 k = 0; k < np; k++) {
				u32 p = extra.v[at++];
				if (t == T_BOOL_ID) { if (NK(p) == N_BOOL) got[NX(p) ? 1 : 0] = 1; continue; }
				u32 lo = NONE, hi = NONE;
				span_of(p, &lo, &hi);
				if (lo == NONE) continue;
				while (lo + 2 < toks.n && toks.v[lo + 1].kind == T_DOT && (toks.v[lo + 2].kind == T_TIDENT || toks.v[lo + 2].kind == T_IDENT)) lo += 2;   /* Color.Red: the last name */
				for (u32 v = 0; v < nv && v < 256; v++) if (tfields.v[types.v[t].fields + v].name == TOKSTR(lo)) got[v] = 1;
			}
			at++;   /* the body */
		}
		char miss[400]; size_t l = 0; u32 nm = 0;
		for (u32 v = 0; v < nv && v < 256; v++) if (!got[v]) {
			const char *vn = t == T_BOOL_ID ? (v ? "true" : "false") : str_of(tfields.v[types.v[t].fields + v].name);
			if (l < 300) l += snprintf(miss + l, sizeof miss - l, "%s%s", nm ? ", " : "", vn);
			nm++;
		}
		if (nm) error_at(iftok, "if x == { } covers not every value, %s missing: list %s, or write else { }", miss, nm > 1 ? "them" : "it");
	}
}

void check_reset(void) {
	tables_n = 0;   /* sema_tables_grow fills the side tables again, in the memory they have */
	main_decl = NONE; main_err_op = NONE; test_decls.n = 0;
	prelude_mod = prelude_array_mod = prelude_map_mod = prelude_string_mod = prelude_core_mod = NONE;
	pr_writer_type = NONE;
	json_mod = NONE; json_defaults.n = 0;
	deffmt_types.n = deffmt_first.n = deffmt_ops.n = 0; free(deffmt_live); deffmt_live = NULL;
	fn_order.n = 0; spawn_types.n = 0; static_order.n = 0;
	if (mtab_cap) memset(mtab_v, 0xff, mtab_cap * sizeof *mtab_v);
	mtab_n = 0;
	cur_mod = 0; next_error_tag = 1;
	mod_uses.n = 0; free(mod_has_use); mod_has_use = NULL; block_uses = 0; use_floor = 0;
	tenv.n = 0; generic_hint = NONE;
	type_insts.n = 0; fn_insts.n = 0; pending_insts.n = 0; inst_ctx = NONE; sort_cmps.n = 0;
	filling_types = 0; own_checks.n = 0; build_flags_asked.n = 0;
	dead_nodes.n = 0; have_build = 0; fnptr_types.n = 0; pending_uses.n = 0;
	locals.n = 0; scope_marks.n = 0; paths.n = 0; st.n = 0; loops.n = 0; narrows.n = 0;
	fsig = NULL; fsig_id = 0; fret = 0; reach = 0; arena_depth = 0;
	if (mod_pub) { for (u32 i = 0; i < mod_pub_n; i++) free(mod_pub[i].v); free(mod_pub); mod_pub = NULL; }
	suppress_use = 0; in_unsafe = 0; for_block_body = NONE; for_node_cur = NONE; write_ctx = 0;
	call_args = NULL; call_nargs = 0; argbuf.n = 0; ctor_written = NONE; ctor_seeded = 0;
	inline_edges.n = 0; fn_spans.n = 0;
	error_hook = NULL;
}
