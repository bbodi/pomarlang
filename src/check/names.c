/* A part of check.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Tables and names: the per-node side tables, the builtin names, the module
 * scope, and the lookups every later part uses.
 * ====================================================================== */

u32 *node_type, *node_ref, *node_cfl, *node_aux;
static U32Map conv_map;
NOINLINE TypeId conv_get(u32 n) { return u32map_get(&conv_map, n); }
NOINLINE void conv_set(u32 n, TypeId t) {
	/* one node in fifty is converted: room for one in thirty-two, so the table is not built again as it fills */
	if (UNLIKELY(!conv_map.cap)) u32map_reserve(&conv_map, nodes.n / 32);
	node_cfl[n] |= C_CONV; u32map_put(&conv_map, n, t);
}
static u32 tables_n, tables_cap;   /* the entries filled, and the room the tables have */
u32 main_decl = NONE;
u32 main_err_op = NONE;
int check_need_main = 1;
int check_only;
int test_build;
int lib_build;
VecU32 export_decls;
VecU32 test_decls;   /* the test_ fns of the _test files, in source order */
VecU32 test_err_ops;
VecU32 fn_order;
VecU32 spawn_types;
VecU32 static_order;
u8 *static_dead;
u32 *fn_nodes;

/* the four tables given back; the next sema_tables_grow makes them again */
void sema_tables_free(void) {
	free(node_type); free(node_ref); free(node_cfl); free(node_aux);
	node_type = node_ref = node_cfl = node_aux = NULL;
	tables_n = tables_cap = 0;
}

void sema_tables_grow(void) {
	if (tables_n >= nodes.n) return;
	u32 n = nodes.n + 1024;
	if (n > tables_cap) {
		/* the first call comes when every file is parsed, so the room is what the nodes need and a quarter more
		   for what checking adds (std bodies, generic instances), not the next power of two */
		u32 cap = n + n / 4;
		size_t bytes = (size_t)cap * sizeof *node_type;
		node_type = xrealloc(node_type, bytes); node_ref = xrealloc(node_ref, bytes);
		node_cfl = xrealloc(node_cfl, bytes); node_aux = xrealloc(node_aux, bytes);
		tables_cap = cap;   /* all four tables reached this size, even if a previous growth stopped early */
	}
	size_t from = tables_n, bytes = (size_t)(n - tables_n) * sizeof *node_type;
	/* bytewise fills: TYPE_BAD is 0, NONE is all ones */
	memset(node_type + from, 0, bytes); memset(node_ref + from, 0xff, bytes);
	memset(node_cfl + from, 0, bytes); memset(node_aux + from, 0xff, bytes);
	tables_n = n;
}

/* ---- builtin names ---- */

const char *bi_names[] = {
	"", "push", "pop", "len", "cap", "clear", "get", "swap_remove", "slice",
	"last", "consume", "drain", "resize", "insert_at", "remove_at",
	"put", "fetch_put", "has", "remove", "get_ptr",
	"equal", "starts_with", "ends_with", "index_of", "push_str", "as_str", "write", "parse_int", "parse_float",
	"trim", "#str_as_bytes",
	"print", "println", "eprintln", "fmt", "panic", "assert", "clone", "forget",
	"some", "#replace", "take_value", "move_out",   /* #replace: mem::replace, like move_out */
	"min", "max", "abs", "clamp",
	"sqrt", "sin", "cos", "tan", "atan2", "floor", "ceil", "round", "pow", "exp", "log",
	"asin", "acos", "atan", "log2", "hypot", "fmod", "sort", "sort_by",
	"wrapping_add", "wrapping_sub", "wrapping_mul", "popcount", "ctz", "clz",
	"each", "each_indexed", "range", "split_byte",
	/* not identifiers: only a #builtin fn declaration reaches them */
	"#with_cap", "#with_len", "#ptr", "#from_ptr", "#as_bytes", "#as_bytes_mut", "#byte_size",
	"mem::at", "mem::write",
	"#thread_spawn", "#thread_join", "#thread_detach", "#chan_make", "#chan_send", "#chan_recv", "#chan_try_recv", "#chan_close", "#chan_len", "#chan_each",
	"#build_flag",
	"ensure_cap", "try_push", "try_push_str", "try_insert_at", "try_resize", "try_put",
	"#free",
	"#dump", "#debugger",
};
static StrId bi_ids[BI_COUNT];
static StrId bi_op_ns, bi_mem_ns;   /* implicit module qualifiers */

/* the builtin a mem:: name stands for, or 0 */
static int mem_builtin(StrId name) {
	const char *s = str_of(name);
	if (!strcmp(s, "move_out")) return BI_MOVE_OUT;
	if (!strcmp(s, "replace")) return BI_REPLACE;
	if (!strcmp(s, "at")) return BI_MEM_AT;
	if (!strcmp(s, "write")) return BI_MEM_WRITE;
	return 0;
}
/* the builtins whose call carries #unsafe */
static int bi_is_marked(int b) {
	return b == BI_FROM_PTR || b == BI_FORGET || b == BI_MOVE_OUT || b == BI_MEM_AT || b == BI_MEM_WRITE;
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
u32 module_lookup(u32 mod, StrId name) {
	if (!mtab_cap) return NONE;
	u64 k = ((u64)mod << 32) | name;
	u32 h = mhash(k) & (mtab_cap - 1);
	while (mtab_v[h] != NONE) { if (mtab_k[h] == k) return mtab_v[h]; h = (h + 1) & (mtab_cap - 1); }
	return NONE;
}

/* ---- the source location type, for #caller_location ---- */
static int checking_default;   /* checking a parameter's default: #caller_location may appear */

/* sourceloc_type is std/core.pmr's SourceCodeLocation; code generation fills its file and line fields */
u32 sourceloc_file_off, sourceloc_line_off;
static void source_location_type(void) {
	u32 od = prelude_core_mod != NONE ? module_lookup(prelude_core_mod, intern_c("Ordering")) : NONE;
	ordering_type = od != NONE && decls.v[od].kind == D_TYPE ? decls.v[od].type : TYPE_BAD;
	u32 d = prelude_core_mod != NONE ? module_lookup(prelude_core_mod, intern_c("SourceCodeLocation")) : NONE;
	if (d == NONE || decls.v[d].kind != D_TYPE) { sourceloc_type = TYPE_BAD; return; }
	TypeId t = decls.v[d].type; Type *ty = &types.v[t];
	int file = 0, line = 0;
	for (u32 k = 0; k < ty->count; k++) {
		TField f = tfields.v[ty->fields + k];
		if (f.name == intern_c("file") && f.type == TYPE_STR) { file = 1; sourceloc_file_off = f.offset; }
		if (f.name == intern_c("line") && f.type == TYPE_INT) { line = 1; sourceloc_line_off = f.offset; }
	}
	if (!file || !line) error_at(decls.v[d].tok, "SourceCodeLocation needs file: Str and line: int");
	sourceloc_type = t;
}

static StrId joined_name(StrId first, char sep, StrId last) {
	char small[512];
	size_t a = str_len(first), b = str_len(last), n = a + 1 + b;
	char *s = n <= sizeof small ? small : xrealloc(NULL, n);
	memcpy(s, str_of(first), a); s[a] = sep; memcpy(s + a + 1, str_of(last), b);
	StrId id = intern(s, (u32)n);
	if (s != small) free(s);
	return id;
}
static StrId op_key(StrId name, StrId tyname) {
	return tyname == NONE ? name : joined_name(name, '@', tyname);
}
/* The first parameter name used to distinguish ordinary same-name overloads. */
static StrId type_nominal(TypeId t) {
	if (TK(t) == TY_PTR) t = types.v[t].a;
	if (types.v[t].flags & TF_VARIANT) t = types.v[t].a;
	switch (TK(t)) {
	case TY_STR: return intern_c("Str");
	case TY_STRING: return intern_c("String");
	case TY_ARRAY: return intern_c("Array");
	case TY_SLICE: return intern_c("Slice");
	case TY_MAP: return intern_c("Map");
	case TY_OPT: return intern_c("Maybe");
	default: return types.v[t].name;
	}
}
/* per module, its D_IMPORT decls in the order they were made: new_decl is the only maker of decls */
static VEC(VecU32) mod_imports;

static u32 new_decl(int kind, u32 mod, StrId name, u32 node, u32 tok) {
	Decl d = {0}; d.hook = NONE;
	d.kind = (u8)kind; d.mod = (u16)mod; d.name = name; d.node = node; d.type = TYPE_BAD; d.aux = NONE; d.aux2 = 0; d.tok = tok;
	vpush(decls, d);
	if (kind == D_IMPORT) {
		while (mod_imports.n <= (u16)mod) { VecU32 none = {0}; vpush(mod_imports, none); }
		vpush(mod_imports.v[(u16)mod], decls.n - 1);
	}
	return decls.n - 1;
}

/* ---- names ---- */
static StrId S_Maybe, S_Str, S_String, S_Array, S_Slice, S_Map, S_Result, S_Nothing, S_Never, S_NoCopy, S_value,
	S_main, S_ptr, S_len, S_cap, S_file, S_line, S_blank;
static u32 cur_mod;
static u32 cur_fn = NONE;   /* the function check_fn is in */
static TypeId ctor_fields_of = NONE;   /* the struct whose constructor call check_args is checking: a field named where a parameter goes gets a hint */
static u32 next_error_tag = 1;

static int is_builtin_type_name(StrId s) {
	return s == S_Maybe || s == S_Str || s == S_String || s == S_Array || s == S_Slice || s == S_Map || s == S_Nothing || s == S_Never || s == S_NoCopy;
}

/* use: the pub names of an imported module, visible bare. A top-level use belongs to its module (all its
   files), a use in a block to the rest of that block. Lookups try the uses only where they would otherwise fail, and only when
   some file has a use (parsed_use). */
typedef struct { u32 owner, target, tok; } ModUse;
static VEC(ModUse) mod_uses;
static u8 *mod_has_use;       /* per module: it has a top-level use */
static u32 block_uses;        /* use statements met in the function being checked */
static u32 use_floor;         /* block uses below this locals index belong to the function an instantiation interrupted */
static COLD u32 use_lookup(u32 mod, StrId name, u32 tok);
enum { NEAR_VALUE, NEAR_FN, NEAR_TYPE, NEAR_MODULE, NEAR_CTOR /* Type.f: a fn of the type's module only */ };
static COLD const char *did_you_mean(StrId name, int kind, u32 mod);

/* ---- prelude and module qualifiers ---- */
PreludeModule prelude_modules[PRE_COUNT] = {
	[PRE_STR]    = {"str",    NONE, NONE},
	[PRE_ARRAY]  = {"array",  NONE, NONE},
	[PRE_MAP]    = {"map",    NONE, NONE},
	[PRE_STRING] = {"string", NONE, NONE},
	[PRE_CORE]   = {"core",   NONE, NONE},
};

/* Lookup priorities are permutations of the same slots. A diagnostic may swap its first
   choice with the receiver's module, so only it works on a local copy. */
static const u8 prelude_type_order[] = {PRE_STRING, PRE_STR, PRE_CORE, PRE_ARRAY, PRE_MAP};
static const u8 prelude_fn_order[] = {PRE_STR, PRE_CORE, PRE_ARRAY, PRE_MAP, PRE_STRING};
static const u8 prelude_hint_order[] = {PRE_ARRAY, PRE_MAP, PRE_STR, PRE_STRING, PRE_CORE};
typedef char prelude_orders_complete[sizeof prelude_type_order == PRE_COUNT && sizeof prelude_fn_order == PRE_COUNT &&
	sizeof prelude_hint_order == PRE_COUNT ? 1 : -1];

int is_prelude_mod(u32 m) {
	if (m == NONE) return 0;
	for (u32 i = 0; i < PRE_COUNT; i++) if (prelude_modules[i].mod == m) return 1;
	return 0;
}

static int is_prelude_name(const char *name) {
	for (u32 i = 0; i < PRE_COUNT; i++) if (!strcmp(prelude_modules[i].name, name)) return 1;
	return 0;
}

/* Constructor lookup has already tried the current module. */
static u32 prelude_type_except(StrId name, u32 skip) {
	for (u32 i = 0; i < PRE_COUNT; i++) {
		u32 m = prelude_modules[prelude_type_order[i]].mod;
		if (m >= mods.n || m == skip) continue;
		u32 d = module_lookup(m, name);
		if (d != NONE && decls.v[d].kind == D_TYPE && (decls.v[d].flags & DF_PUB)) return d;
	}
	return NONE;
}
u32 prelude_type_decl(StrId name) { return prelude_type_except(name, NONE); }

/* A qualifier names an import first, then a prelude module, then the current module. */
u32 qual_module(u32 mod, StrId name) {
	u32 d = module_lookup(mod, name);
	if (d != NONE) {
		if (decls.v[d].kind != D_IMPORT) return NONE;
		decls.v[d].aux2 |= IMPORT_NAMED;
		return decls.v[d].aux;
	}
	for (u32 i = 0; i < PRE_COUNT; i++)
		if (name == prelude_modules[i].qualifier) return prelude_modules[i].mod;
	if (name == bi_mem_ns) return prelude_mem_mod;
	if (name == bi_op_ns) return prelude_op_mod;
	if (mod < mods.n && mods.v[mod].name == name) return mod;
	return NONE;
}

/* d is an import whose name something else declares too: that was reported once, where it is declared */
static int import_clash(u32 d) { return decls.v[d].kind == D_IMPORT && (decls.v[d].aux2 & IMPORT_CLASH); }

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
		if (src) {
			free(src);
			error_code_at(tok, DCODE_NOT_IMPORTED_MODULE, name, "%s is not imported: write import \"std/%s\"", str_of(name), str_of(name));
		} else error_at(tok, "%s is not an imported module%s", str_of(name), did_you_mean(name, NEAR_MODULE, mod));
	}
	return m;
}

/* a module as the current module names it: its import alias, or for the prelude,
   which nobody imports, the name of its std file */
static const char *mod_shown(u32 m) {
	if (cur_mod < mod_imports.n) {
		VecU32 *imports = &mod_imports.v[cur_mod];
		for (u32 i = 0; i < imports->n; i++)
			if (decls.v[imports->v[i]].aux == m) return str_of(decls.v[imports->v[i]].name);
	}
	for (u32 i = 0; i < PRE_COUNT; i++)
		if (m == prelude_modules[i].mod) return prelude_modules[i].name;
	if (m == prelude_mem_mod) return "mem";
	if (m == prelude_op_mod) return "op";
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
							if (TK(receiver) == TY_STRING && !strncmp(p, "Str", 3) && (p[3] == ')' || p[3] == ',' || p[3] == ' ')) return 1;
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

static COLD int shared_value(u32 n, u32 d);

/* Cold path, imported names first, then at most three std alternatives in stable
   alphabetical order; imported_only stops before those. No persistent cache: library clients can change std/overlays. */
static COLD const char *module_function_hint(StrId name, TypeId receiver, int imported_only) {
	static char out[2048]; out[0] = 0;
	const char *nm = str_of(name);
	int dot = receiver != NONE;
	for (u32 d = 0; d < decls.n; d++) if (decls.v[d].kind == D_IMPORT && decls.v[d].mod == cur_mod) {
		u32 f = module_lookup(decls.v[d].aux, name);
		if (f != NONE && (decls.v[f].kind == D_FN || decls.v[f].kind == D_EXTERN) && (decls.v[f].flags & DF_PUB)) {
			if (dot && !(decls.v[f].flags & DF_BUILTIN)) {   /* a #builtin fn has no Sig to read a parameter from */
				if (decls.v[f].flags & DF_GENERIC) continue;
				Sig *sig = &sigs.v[decls.v[f].aux];
				if (!sig->np) continue;
				TypeId pt = sparams.v[sig->pstart].type;
				if (TK(pt) == TY_PTR) pt = types.v[pt].a;
				if (pt != receiver && !(pt == TYPE_STR && TK(receiver) == TY_STRING)) continue;
			}
			snprintf(out, sizeof out, "; write %s::%s(%s)", str_of(decls.v[d].name), nm, dot ? "receiver, ..." : "..."); return out;
		}
	}
	if (imported_only) return out;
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
		if (is_prelude_name(module)) {
			prelude = 1; continue;
		}
		int pos = 0; while (pos < nf && strcmp(found[pos], module) < 0) pos++;
		if (pos < nf && !strcmp(found[pos], module)) continue;
		if (pos >= 3) continue;
		if (nf < 3) nf++;
		for (int i = nf - 1; i > pos; i--) memcpy(found[i], found[i - 1], sizeof found[i]);
		strcpy(found[pos], module);
	}
	closedir(dir);
	size_t at = 0;
	for (int i = 0; i < nf; i++) {
		/* A colliding local module name needs an explicit fresh alias. */
		char alias[280]; snprintf(alias, sizeof alias, "%.255s", found[i]);
		u32 d = module_lookup(cur_mod, intern_c(alias));
		if (d != NONE) snprintf(alias, sizeof alias, "%.255s_std", found[i]);
		int written = snprintf(out + at, sizeof out - at, "%simport \"std/%s\"%s%s and write %s::%s(%s)",
			i ? "; or " : "; ", found[i], d != NONE ? " as " : "", d != NONE ? alias : "", alias, nm, dot ? "receiver, ..." : "...");
		if (written < 0 || (size_t)written >= sizeof out - at) break;
		at += (size_t)written;
	}
	if (!nf && prelude && !dot) snprintf(out, sizeof out, "; %s is called on a value: x.%s(...)", nm, nm);
	return out;
}

/* A name from another module must be pub. */
static int visible(u32 d, u32 tok) {
	if (decls.v[d].mod != cur_mod && !(decls.v[d].flags & DF_PUB)) {
		u32 dn = decls.v[d].node;
		if (decls.v[d].kind == D_FN && NK(dn) == N_FN && NB(dn) && NB(dn) == NT(dn))
			error_at(tok, "the constructor fn %s is private to module %s", str_of(TOKSTR(NT(dn))), mod_shown(decls.v[d].mod));
		else
		error_at(tok, "%s is private to module %s", str_of(decls.v[d].name), mod_shown(decls.v[d].mod));
		return 0;
	}
	return 1;
}

static TypeId resolve_type(u32 n);
