/* Loading a program: the files of each module, the imports they name, the prelude, the import order,
   and the build constants #build reads. */
#include "load.h"
#include "os.h"
#ifndef _MSC_VER
#include <unistd.h>
#endif

VecModule mods;
VecU32 module_init_order;
char std_dir[4096], vendor_dir[4096];
const char *files_os = HOST_OS;
int test_load;
int load_lenient;
int build_release, build_wasm;
#if defined(__aarch64__) || defined(_M_ARM64)
const char *build_arch = "arm64";
#else
const char *build_arch = "x64";
#endif
const char **build_flags;
u32 n_build_flags;

/* ---- files, and the overlays that stand for some of them ---- */
typedef struct { char *path, *text; u32 len; } Overlay;
static VEC(Overlay) overlays;

static int overlay_find(const char *path) {
	char p[8192]; snprintf(p, sizeof p, "%s", path); norm_path(p);
	for (u32 i = 0; i < overlays.n; i++) if (!strcmp(overlays.v[i].path, p)) return (int)i;
	return -1;
}
void load_overlay(const char *path, const char *text, u32 len) {
	int i = overlay_find(path);
	if (i < 0) {
		Overlay o = {0};
		char p[8192]; snprintf(p, sizeof p, "%s", path); norm_path(p);
		o.path = xstrdup(p);
		vpush(overlays, o);
		i = (int)overlays.n - 1;
	}
	Overlay *o = &overlays.v[i];
	free(o->text);
	o->text = xrealloc(NULL, (size_t)len + 1); memcpy(o->text, text, len); o->text[len] = 0;
	o->len = len;
}
/* the text of path's overlay, or NULL; it lasts until the overlay changes */
const char *load_overlay_text(const char *path, u32 *len) {
	int i = overlay_find(path);
	if (i < 0) return NULL;
	*len = overlays.v[i].len;
	return overlays.v[i].text;
}
void load_overlay_drop(const char *path) {
	int i = overlay_find(path);
	if (i < 0) return;
	free(overlays.v[i].path); free(overlays.v[i].text);
	overlays.v[i] = overlays.v[--overlays.n];
}

char *read_file(const char *path, u32 *len) {
	if (overlays.n) {
		int i = overlay_find(path);
		if (i >= 0) {
			*len = overlays.v[i].len;
			char *b = xrealloc(NULL, (size_t)*len + 1); memcpy(b, overlays.v[i].text, (size_t)*len + 1);
			return b;
		}
	}
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	if (n < 0) { fclose(f); return NULL; }   /* a directory */
	char *b = xrealloc(NULL, (size_t)n + 1);
	if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
	b[n] = 0; fclose(f);
	*len = (u32)n;
	return b;
}

char *dir_of(const char *p) {
	const char *s = strrchr(p, '/');
	if (!s) return xstrdup(".");
	char *d = xrealloc(NULL, (size_t)(s - p) + 1); memcpy(d, p, (size_t)(s - p)); d[s - p] = 0;
	return d;
}

/* name_linux, name_macos, name_windows, name_wasm, name_unix: the OS the suffix names, and the
   length of name; NULL for a plain module name */
const char *os_suffix(const char *name, size_t len, size_t *base_len) {
	static const char *oses[] = {"linux", "macos", "windows", "wasm", "unix"};
	for (int i = 0; i < 5; i++) {
		size_t l = strlen(oses[i]);
		if (len > l + 1 && name[len - l - 1] == '_' && !memcmp(name + len - l, oses[i], l)) { *base_len = len - l - 1; return oses[i]; }
	}
	return NULL;
}
int is_unix(const char *os) { return !strcmp(os, "linux") || !strcmp(os, "macos"); }
int os_matches(const char *os) { return !strcmp(os, files_os) || (!strcmp(os, "unix") && is_unix(files_os)); }
int ends_with(const char *s, const char *suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }

/* p with "." and "dir/.." taken out, in place: the one spelling a module is known by */
void norm_path(char *p) {
	char *seg[512]; int n = 0, abs = p[0] == '/';
	char *save = NULL;
	for (char *t = strtok_r(p + abs, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
		if (!strcmp(t, ".")) continue;
		if (!strcmp(t, "..") && n > 0 && strcmp(seg[n - 1], "..")) { n--; continue; }
		if (!strcmp(t, "..") && abs) continue;
		if (n == 512) fatal("path too deep");
		seg[n++] = t;
	}
	char out[8192]; size_t o = 0;
	if (abs) out[o++] = '/';
	for (int i = 0; i < n; i++) o += (size_t)snprintf(out + o, sizeof out - o, "%s%s", i ? "/" : "", seg[i]);
	if (!o) out[o++] = '.';
	out[o] = 0;
	memcpy(p, out, o + 1);
}

void load_fail(const char *fmt, ...) {
	char buf[8192];
	va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	if (diag_collect) error_at(NONE, "%s", buf);
	else { phase_break(); fprintf(stderr, "pomar: %s\n", buf); n_errors++; }
}

/* ---- modules ---- */

/* one file of a module, from src (taken over); the file's index */
static u32 add_file(const char *path, char *src, u32 len, StrId import_path, u32 unit, StrId name) {
	Module m = {0};
	m.src = src; m.src_len = len;
	m.path = xstrdup(path);
	m.name = name;
	m.import_path = import_path;
	m.unit = unit;
	m.root = NONE;
	{	/* a file straight in the std folder is std: only it may declare #builtin */
		size_t sl = strlen(std_dir);
		if (!strncmp(path, std_dir, sl) && path[sl] == '/' && !strchr(path + sl + 1, '/')) { m.is_std = 1; m.std_name = m.name; }
	}
	vpush(mods, m);
	u32 mi = mods.n - 1;
	if (mods.n > 65000) fatal("too many modules");
	lex_module(mi);
	parse_module(mi);
	return mi;
}

/* one file of a module; -1 when it cannot be read */
static int load_file(const char *path, StrId import_path, u32 unit, StrId name) {
	u32 len;
	char *src = read_file(path, &len);
	if (!src) return -1;
	return (int)add_file(path, src, len, import_path, unit, name);
}

/* The module at prefix (a path without .pmr): prefix.pmr, then prefix_unix.pmr and prefix_<os>.pmr
   for the target, and in a pomar test build prefix_test.pmr, prefix_unix_test.pmr and
   prefix_<os>_test.pmr. Its files get consecutive indices; the first one is the module. A file that
   is not .pmr is a module on its own. */
u32 load_module(const char *prefix, const char *exact, StrId import_path, u32 tok) {
	char key[8192];
	snprintf(key, sizeof key, "%s", exact ? exact : prefix);
	norm_path(key);
	for (u32 i = 0; i < mods.n; i++) if (mods.v[i].key && !strcmp(mods.v[i].key, key)) return i;
	const char *base = strrchr(exact ? exact : prefix, '/'); base = base ? base + 1 : exact ? exact : prefix;
	const char *dot = exact ? strrchr(base, '.') : NULL;
	StrId name = intern(base, dot ? (u32)(dot - base) : (u32)strlen(base));
	u32 unit = mods.n;
	char path[8192];
	if (exact) load_file(exact, import_path, unit, name);
	else {
		snprintf(path, sizeof path, "%s.pmr", prefix);
		load_file(path, import_path, unit, name);
		if (is_unix(files_os)) { snprintf(path, sizeof path, "%s_unix.pmr", prefix); load_file(path, import_path, unit, name); }
		snprintf(path, sizeof path, "%s_%s.pmr", prefix, files_os);
		load_file(path, import_path, unit, name);
		if (test_load && mods.n > unit) {   /* a test build: the _test files join the module, after its other files */
			for (int i = 0; i < 3; i++) {
				if (i == 1 && !is_unix(files_os)) continue;
				snprintf(path, sizeof path, i == 0 ? "%s_test.pmr" : i == 1 ? "%s_unix_test.pmr" : "%s_%s_test.pmr", prefix, files_os);
				int f = load_file(path, import_path, unit, name);
				if (f >= 0) mods.v[f].is_test = 1;
			}
		}
	}
	if (mods.n == unit) {
		/* only on the way to the error: does the module have files for other OSes */
		static const char *oses[] = {"linux", "macos", "windows", "wasm", "unix"};
		int other = 0;
		for (int i = 0; i < 5 && !exact; i++) { snprintf(path, sizeof path, "%s_%s.pmr", prefix, oses[i]); other |= access(path, R_OK) == 0; }
		const char *b = strrchr(prefix ? prefix : exact, '/'); b = b ? b + 1 : prefix ? prefix : exact;
		char msg[8192];
		if (other) snprintf(msg, sizeof msg, "module %s has no file for %s: no %s.pmr%s%s%s or %s_%s.pmr", import_path != NONE ? str_of(import_path) : prefix,
			files_os, b, is_unix(files_os) ? ", " : "", is_unix(files_os) ? b : "", is_unix(files_os) ? "_unix.pmr" : "", b, files_os);
		else snprintf(msg, sizeof msg, "cannot read %s%s%s", tok != NONE ? "module " : "", exact ? exact : prefix, exact ? "" : ".pmr");
		if (tok != NONE) error_at(tok, "%s", msg); else load_fail("%s", msg);
		if (!load_lenient) { for (u32 i = 0; i < diags.n; i++) diag_print(&diags.v[i]); exit(1); }
		/* the library goes on with an empty module, so the rest of the program still checks */
		snprintf(path, sizeof path, "%s%s", exact ? exact : prefix, exact ? "" : ".pmr");
		add_file(path, xcalloc(1), 0, import_path, unit, name);
	}
	mods.v[unit].key = xstrdup(key);
	return unit;
}

/* the main file's module: x_linux.pmr builds module x; x_test.pmr is x's in pomar test */
int load_root(const char *file) {
	const char *b = strrchr(file, '/'); b = b ? b + 1 : file;
	size_t fl = strlen(file), bl;
	if (fl > 4 && !strcmp(file + fl - 4, ".pmr")) {
		size_t nl = strlen(b) - 4;
		int is_tf = nl > 5 && !memcmp(b + nl - 5, "_test", 5);
		if (is_tf && !test_build) { load_fail("%s is a test file: pomar test builds and runs it", file); return 1; }
		if (is_tf) nl -= 5;
		const char *os = os_suffix(b, nl, &bl);
		if (os && !os_matches(os)) { load_fail("%s is a file for %s, and this build is for %s", file, os, files_os); return 1; }
		char prefix[8192]; snprintf(prefix, sizeof prefix, "%.*s", (int)(b - file + (os ? bl : nl)), file);
		test_load = test_build;
		load_module(prefix, NULL, NONE, NONE);
	} else load_module(NULL, file, NONE, NONE);
	return 0;
}

/* the prelude: std/str.pmr, array.pmr, map.pmr and string.pmr declare Str, Array, Map and String and
   their functions, std/core.pmr the free ones; all are in every program */
void load_prelude(void) {
	static const struct { const char *file, *name; u32 *mod; } prelude[] = {
		{"str", "std_str", &prelude_mod}, {"array", "std_array", &prelude_array_mod}, {"map", "std_map", &prelude_map_mod},
		{"string", "std_string", &prelude_string_mod}, {"core", "std_core", &prelude_core_mod},
	};
	for (int i = 0; i < 5; i++) {
		char path[8192]; snprintf(path, sizeof path, "%s/%s", std_dir, prelude[i].file);
		*prelude[i].mod = load_module(path, NULL, NONE, NONE);
		/* not named str, array, map: the symbols of a user's own module of that name must not collide */
		mods.v[*prelude[i].mod].name = intern(prelude[i].name, (u32)strlen(prelude[i].name));
	}
}

/* follow imports breadth first; modules[0] is the main module */
void load_imports(const char *root_dir) {
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		sema_tables_grow();
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if (NK(n) != N_IMPORT) continue;
			const char *ip = str_of(NA(n));
			const char *last = strrchr(ip, '/'); last = last ? last + 1 : ip;
			size_t bl; const char *os = os_suffix(last, strlen(last), &bl);
			if (os) {
				error_at(NT(n), "%s is the %s file of module %.*s, import \"%.*s\"", last, os, (int)(last - ip + bl), ip, (int)(last - ip + bl), ip);
				node_aux[n] = mods.v[mi].unit;   /* any module: checking stops before it matters */
				continue;
			}
			if (ends_with(last, "_test")) {
				int ml = (int)(last - ip + strlen(last) - 5);
				error_at(NT(n), "%s is the test file of module %.*s, import \"%.*s\"", last, ml, ip, ml, ip);
				node_aux[n] = mods.v[mi].unit;   /* any module: checking stops before it matters */
				continue;
			}
			char path[8192];
			if (!strncmp(ip, "std/", 4)) snprintf(path, sizeof path, "%s/%s", std_dir, ip + 4);
			else if (!strncmp(ip, "vendor/", 7)) snprintf(path, sizeof path, "%s/%s", vendor_dir, ip + 7);
			else if (!strncmp(ip, "./", 2) || !strncmp(ip, "../", 3)) {
				/* relative to the importing file's folder */
				char *d = dir_of(mods.v[mi].path);
				snprintf(path, sizeof path, "%s/%s", d, ip);
				free(d);
				norm_path(path);
			}
			else snprintf(path, sizeof path, "%s/%s", root_dir, ip);
			u32 target = load_module(path, NULL, NA(n), NT(n));
			sema_tables_grow();
			node_aux[n] = target;
		}
	}
}

/* imports must not form a cycle */
static int visit(u32 m, u8 *state, VecU32 *order) {
	if (state[m] == 2) return 1;
	if (state[m] == 1) {
		if (diag_collect) error_at(NONE, "import cycle through %s", mods.v[m].path);
		else { phase_break(); fprintf(stderr, "error: import cycle through %s\n", mods.v[m].path); n_errors++; }
		return 0;
	}
	state[m] = 1;
	for (u32 f = m; f < mods.n && mods.v[f].unit == m; f++) {   /* the module's files, in order */
		u32 root = mods.v[f].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			/* an import that named a module's OS or test file points back at its own module, after its error */
			if (NK(n) == N_IMPORT && node_aux[n] != m && !visit(node_aux[n], state, order)) return 0;
		}
	}
	state[m] = 2;
	vpush(*order, m);
	return 1;
}
int load_order(void) {
	u8 *state = xcalloc(mods.n);
	int ok = 1;
	for (u32 m = 0; m < mods.n && ok; m++) if (mods.v[m].unit == m) ok = visit(m, state, &module_init_order);
	free(state);
	return !ok;
}

void load_reset(void) {
	for (u32 i = 0; i < mods.n; i++) { free(mods.v[i].path); free(mods.v[i].src); free(mods.v[i].line_start); free(mods.v[i].key); }
	mods.n = 0;
	module_init_order.n = 0;
	test_load = 0;
}

/* ---- #build ---- */
int build_value(const char *key, const char **str) {
	static const char *oses[] = {"linux", "macos", "windows", "wasm"};
	const char *os = build_wasm ? "wasm" : files_os;
	if (!strcmp(key, "debug")) return !build_release;
	if (!strcmp(key, "release")) return build_release;
	if (!strcmp(key, "test")) return test_build;
	for (int i = 0; i < 4; i++) if (!strcmp(key, oses[i])) return !strcmp(os, key);
	if (!strcmp(key, "unix")) return is_unix(os);
	if (!strcmp(key, "x64")) return !build_wasm && !strcmp(build_arch, "x64");
	if (!strcmp(key, "arm64")) return !build_wasm && !strcmp(build_arch, "arm64");
	if (!strcmp(key, "os")) { *str = os; return 2; }
	if (!strcmp(key, "arch")) { *str = build_wasm ? "wasm32" : build_arch; return 2; }
	return -1;
}
