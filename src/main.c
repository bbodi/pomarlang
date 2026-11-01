/* The driver: load the modules a program imports, check them, generate code, link. */
#include "sema.h"
#include "tinygen.h"
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <errno.h>
#include <limits.h>

VecModule mods;
VecU32 module_init_order;

int fmt_main(int argc, char **argv);
int gen_program(const char *base, int emit_c, int threads, char *objs, size_t cap);
extern int gen_release;
extern int gen_trace, gen_shadow, gen_trace_slots;
extern int gen_arch, gen_os, gen_dwarf;

static char exe_dir[4096];
static char std_dir[4096];
static char vendor_dir[4096];

static char *read_file(const char *path, u32 *len) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	char *b = xrealloc(NULL, (size_t)n + 1);
	if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
	b[n] = 0; fclose(f);
	*len = (u32)n;
	return b;
}

static char *dir_of(const char *p) {
	const char *s = strrchr(p, '/');
	if (!s) return xstrdup(".");
	char *d = xrealloc(NULL, (size_t)(s - p) + 1); memcpy(d, p, (size_t)(s - p)); d[s - p] = 0;
	return d;
}

/* The OS a build is for, which picks the files of a module: linux, macos, windows or wasm */
#if defined(_WIN32)
#define HOST_OS "windows"
#elif defined(__APPLE__)
#define HOST_OS "macos"
#else
#define HOST_OS "linux"
#endif
/* the OS whose files a module reads: the --target OS, or wasm, or pomar check --os */
static const char *files_os = HOST_OS;

/* name_linux, name_macos, name_windows, name_wasm, name_unix: the OS the suffix names, and the
   length of name; NULL for a plain module name */
static const char *os_suffix(const char *name, size_t len, size_t *base_len) {
	static const char *oses[] = {"linux", "macos", "windows", "wasm", "unix"};
	for (int i = 0; i < 5; i++) {
		size_t l = strlen(oses[i]);
		if (len > l + 1 && name[len - l - 1] == '_' && !memcmp(name + len - l, oses[i], l)) { *base_len = len - l - 1; return oses[i]; }
	}
	return NULL;
}
static int is_unix(const char *os) { return !strcmp(os, "linux") || !strcmp(os, "macos"); }
static int os_matches(const char *os) { return !strcmp(os, files_os) || (!strcmp(os, "unix") && is_unix(files_os)); }

static int ends_with(const char *s, const char *suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }

/* pomar test: the modules being tested read their _test files; the ones they import do not */
static int test_load;

/* one file of a module; -1 when it cannot be read */
static int load_file(const char *path, StrId import_path, u32 unit, StrId name) {
	Module m = {0};
	m.src = read_file(path, &m.src_len);
	if (!m.src) return -1;
	m.path = xstrdup(path);
	m.name = name;
	m.import_path = import_path;
	m.unit = unit;
	{	/* a file straight in the std folder is std: only it may declare #builtin */
		size_t sl = strlen(std_dir);
		if (!strncmp(path, std_dir, sl) && path[sl] == '/' && !strchr(path + sl + 1, '/')) { m.is_std = 1; m.std_name = m.name; }
	}
	vpush(mods, m);
	u32 mi = mods.n - 1;
	if (mods.n > 65000) fatal("too many modules");
	lex_module(mi);
	parse_module(mi);
	return (int)mi;
}

/* p with "." and "dir/.." taken out, in place: the one spelling a module is known by */
static void norm_path(char *p) {
	char *seg[512]; int n = 0, abs = p[0] == '/';
	for (char *t = strtok(p + abs, "/"); t; t = strtok(NULL, "/")) {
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

/* The module at prefix (a path without .pmr): prefix.pmr, then prefix_unix.pmr and prefix_<os>.pmr
   for the target, and in a pomar test build prefix_test.pmr, prefix_unix_test.pmr and
   prefix_<os>_test.pmr. Its files get consecutive indices; the first one is the module. A file that
   is not .pmr is a module on its own. */
static u32 load_module(const char *prefix, const char *exact, StrId import_path, u32 tok) {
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
		const char *b = strrchr(prefix, '/'); b = b ? b + 1 : prefix;
		char msg[8192];
		if (other) snprintf(msg, sizeof msg, "module %s has no file for %s: no %s.pmr%s%s%s or %s_%s.pmr", import_path != NONE ? str_of(import_path) : prefix,
			files_os, b, is_unix(files_os) ? ", " : "", is_unix(files_os) ? b : "", is_unix(files_os) ? "_unix.pmr" : "", b, files_os);
		else snprintf(msg, sizeof msg, "cannot read %s%s%s", tok != NONE ? "module " : "", exact ? exact : prefix, exact ? "" : ".pmr");
		if (tok != NONE) error_at(tok, "%s", msg); else fprintf(stderr, "pomar: %s\n", msg);
		exit(1);
	}
	mods.v[unit].key = xstrdup(key);
	return unit;
}

/* follow imports breadth first; modules[0] is the main module */
static void load_imports(const char *root_dir) {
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
				node_aux[n] = mi;   /* any module: checking stops before it matters */
				continue;
			}
			if (ends_with(last, "_test")) {
				int ml = (int)(last - ip + strlen(last) - 5);
				error_at(NT(n), "%s is the test file of module %.*s, import \"%.*s\"", last, ml, ip, ml, ip);
				node_aux[n] = mi;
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
	if (state[m] == 1) { fprintf(stderr, "error: import cycle through %s\n", mods.v[m].path); n_errors++; return 0; }
	state[m] = 1;
	for (u32 f = m; f < mods.n && mods.v[f].unit == m; f++) {   /* the module's files, in order */
		u32 root = mods.v[f].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if (NK(n) == N_IMPORT && !visit(node_aux[n], state, order)) return 0;
		}
	}
	state[m] = 2;
	vpush(*order, m);
	return 1;
}
static u32 total_lines(void) {
	u32 n = 0;
	for (u32 m = 0; m < mods.n; m++) for (u32 i = 0; i < mods.v[m].src_len; i++) n += mods.v[m].src[i] == '\n';
	return n;
}

/* tinygen's C gives a statement one #line and lets the lines after it count up, so a call
   several C lines into a statement would read as a later source line. The panic-time unwinder
   wants the statement's own line for every instruction: repeat the directive on each line. */
static void repeat_line_directives(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	char *in = xcalloc((size_t)n + 1);
	if (fread(in, 1, (size_t)n, f) != (size_t)n) { fclose(f); return; }
	fclose(f);
	char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *o = fopen(tmp, "wb");
	if (!o) return;
	const char *dir = NULL; size_t dlen = 0; int since = 0;
	for (const char *p = in, *end = in + n; p < end;) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		size_t len = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
		if (p[0] == '#') {
			if (!strncmp(p, "#line ", 6)) { dir = p; dlen = len; since = 0; }
		} else {
			if (dir && since > 0 && len > 1) fwrite(dir, 1, dlen, o);
			since++;
		}
		fwrite(p, 1, len, o);
		p += len;
	}
	fclose(o);
	rename(tmp, path);
}

/* The C compiler and linker, and how it spells things. */
typedef struct { char cc[512]; int msvc; char ld[64]; } Toolchain;

static Toolchain toolchain(const char *name) {
	Toolchain t; memset(&t, 0, sizeof t);
	snprintf(t.cc, sizeof t.cc, "%s", name && *name ? name : "cc");
	const char *base = strrchr(t.cc, '/'); base = base ? base + 1 : t.cc;
	t.msvc = !strcmp(base, "cl") || !strcmp(base, "cl.exe");
	/* the fastest linker on PATH; mold, then lld, else the compiler's default */
	if (!t.msvc && !getenv("POMAR_NO_FAST_LD")) {
		const char *path = getenv("PATH");
		const char *cands[2] = {"mold", "ld.lld"};
		const char *flags[2] = {" -fuse-ld=mold", " -fuse-ld=lld"};
		for (int c = 0; c < 2 && !t.ld[0] && path; c++) {
			char dir[PATH_MAX]; const char *p = path;
			while (*p && !t.ld[0]) {
				const char *e = strchr(p, ':'); size_t n = e ? (size_t)(e - p) : strlen(p);
				snprintf(dir, sizeof dir, "%.*s/%s", (int)n, p, cands[c]);
				if (access(dir, X_OK) == 0) snprintf(t.ld, sizeof t.ld, "%s", flags[c]);
				p = e ? e + 1 : p + n;
			}
		}
	}
	return t;
}

/* the OS the program is built for: picks #library names and only = platforms */
static const char *target_os;

/* what std/build.pmr's #build("key") reads: set before any module is parsed */
static int build_release, build_wasm;
static tyg_arch build_arch;
const char **build_flags;
u32 n_build_flags;
int build_value(const char *key, const char **str) {
	static const char *oses[] = {"linux", "macos", "windows", "wasm"};
	const char *os = build_wasm ? "wasm" : files_os;
	if (!strcmp(key, "debug")) return !build_release;
	if (!strcmp(key, "release")) return build_release;
	if (!strcmp(key, "test")) return test_build;
	for (int i = 0; i < 4; i++) if (!strcmp(key, oses[i])) return !strcmp(os, key);
	if (!strcmp(key, "unix")) return is_unix(os);
	if (!strcmp(key, "x64")) return !build_wasm && build_arch == TYG_ARCH_X64;
	if (!strcmp(key, "arm64")) return !build_wasm && build_arch == TYG_ARCH_ARM64;
	if (!strcmp(key, "os")) { *str = os; return 2; }
	if (!strcmp(key, "arch")) { *str = build_wasm ? "wasm32" : build_arch == TYG_ARCH_ARM64 ? "arm64" : "x64"; return 2; }
	return -1;
}

/* --target: what tinygen writes objects for. Not the host, so zig cc compiles the C and links. */
typedef struct { const char *name, *os, *zig; tyg_arch arch; tyg_os tos; } Target;
static const Target targets[] = {
	{"linux-x64",   "linux",   "x86_64-linux-gnu",   TYG_ARCH_X64,   TYG_OS_LINUX},
	{"linux-arm64", "linux",   "aarch64-linux-gnu",  TYG_ARCH_ARM64, TYG_OS_LINUX},
	{"macos-x64",   "macos",   "x86_64-macos",       TYG_ARCH_X64,   TYG_OS_DARWIN},
	{"macos-arm64", "macos",   "aarch64-macos",      TYG_ARCH_ARM64, TYG_OS_DARWIN},
	{"windows-x64", "windows", "x86_64-windows-gnu", TYG_ARCH_X64,   TYG_OS_WINDOWS},
};


/* #library and #framework in every module, turned into linker arguments for this platform */
static int collect_libraries(Toolchain *tc, int wasm, char *libs, size_t cap) {
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY) continue;
			const char *name = str_of(NA(d));
			const char *only = NULL;
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) {
				const char *key = str_of(extra.v[rec + 1 + 2 * k]), *val = str_of(extra.v[rec + 2 + 2 * k]);
				if (!strcmp(key, "only")) only = val;
				else if (!strcmp(key, target_os)) name = val;
			}
			if (only && strcmp(only, target_os)) continue;
			if (NX(d) == 2) continue;  /* #c_source: compiled by build_c_sources */
			if (wasm) continue;  /* the wasm host provides foreign calls */
			size_t l = strlen(libs);
			if (NX(d)) {  /* #framework */
				if (strcmp(target_os, "macos")) continue;
				snprintf(libs + l, cap - l, " -framework %s", name);
			} else if (tc->msvc) {
				snprintf(libs + l, cap - l, " %s%s", name, ends_with(name, ".lib") ? "" : ".lib");
			} else if (strchr(name, '/') || ends_with(name, ".a") || ends_with(name, ".so") || ends_with(name, ".dylib")) {
				snprintf(libs + l, cap - l, " %s", name);  /* a path to the library file */
			} else {
				char bare[512]; snprintf(bare, sizeof bare, "%s", name);
				if (ends_with(bare, ".lib")) bare[strlen(bare) - 4] = 0;
				snprintf(libs + l, cap - l, " -l%s", bare);
			}
		}
	}
	return 0;
}

/* does the file declare fn main? a text scan, before anything is parsed */
static int declares_main(const char *path) {
	u32 n; char *s = read_file(path, &n);
	if (!s) return 0;
	int found = 0;
	for (char *line = s; line && *line && !found; ) {
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (!strncmp(p, "pub ", 4)) p += 4;
		if (!strncmp(p, "fn main(", 8) || !strncmp(p, "fn main (", 9)) found = 1;
		line = strchr(line, '\n');
		if (line) line++;
	}
	free(s);
	return found;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* pomar build dir: the project is the directory; its one file with fn main is the program */
static char *find_main(const char *dir) {
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/main.pmr", dir);
	if (declares_main(path)) return xstrdup(path);
	DIR *d = opendir(dir);
	if (!d) { fprintf(stderr, "pomar: cannot open directory %s\n", dir); exit(1); }
	char *found[64]; int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (l < 5 || strcmp(e->d_name + l - 4, ".pmr")) continue;
		if (l > 9 && !strcmp(e->d_name + l - 9, "_test.pmr")) continue;   /* a test file is never the program */
		size_t bl; const char *os = os_suffix(e->d_name, l - 4, &bl);
		if (os && !os_matches(os)) continue;   /* another OS's file */
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		if (declares_main(path) && n < 64) found[n++] = xstrdup(path);
	}
	closedir(d);
	if (n == 1) return found[0];
	if (n == 0) { fprintf(stderr, "pomar: no file in %s declares fn main\n", dir); exit(1); }
	qsort(found, (size_t)n, sizeof found[0], cmp_str);
	fprintf(stderr, "pomar: %d files in %s declare fn main, build one of them by name:\n", n, dir);
	for (int i = 0; i < n; i++) fprintf(stderr, "  %s\n", found[i]);
	exit(1);
}

/* does the module compile a C file of its own for this OS (#c_source, the one build_c_sources builds) */
static int module_has_c_source(u32 mi) {
	for (u32 f = mi; f < mods.n && mods.v[f].unit == mi; f++) {
		u32 root = mods.v[f].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY || NX(d) != 2) continue;
			const char *only = NULL;
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) if (!strcmp(str_of(extra.v[rec + 1 + 2 * k]), "only")) only = str_of(extra.v[rec + 2 + 2 * k]);
			if (!only || !strcmp(only, target_os)) return 1;
		}
	}
	return 0;
}

/* --target wasm: a struct crosses by value only to C that clang builds for wasm32 too. Its
   pointer fields are 8 bytes here and 4 in that C, so a struct holding one cannot cross. An extern
   in a module without #c_source is a host import, which would get a pointer to the struct (the
   wasm32 C ABI), not its fields. */
static void check_wasm_ffi(void) {
	for (u32 d = 0; d < decls.n; d++) {
		if (decls.v[d].kind != D_EXTERN) continue;
		Sig *s = &sigs.v[decls.v[d].aux];
		for (u32 i = 0; i <= s->np; i++) {
			TypeId t = i < s->np ? sparams.v[s->pstart + i].type : s->ret;
			u32 tok = i < s->np ? sparams.v[s->pstart + i].tok : decls.v[d].tok;
			if (types.v[t].kind != TY_STRUCT) continue;
			if (ffi_holds_ptr(t)) error_at(tok, "%s holds a pointer, so it can't cross to C by value under --target wasm (C's pointers are 4 bytes there)", type_str(t));
			else if (!module_has_c_source(decls.v[d].mod)) error_at(tok, "%s can't cross by value to %s under --target wasm: no #c_source in this module, so it is a host import", type_str(t), str_of(decls.v[d].name));
		}
	}
}

/* ---- #c_source: a module's own C files, compiled, cached and linked ---- */
static u64 fnv64(const void *p, size_t n, u64 h) {
	const u8 *b = p;
	for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
	return h;
}

/* ~/.cache/pomar/c, where compiled C objects are kept */
static void c_cache_dir(char *cache, size_t cap) {
	const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (xdg && *xdg) snprintf(cache, cap, "%s/pomar", xdg);
	else snprintf(cache, cap, "%s/.cache/pomar", home ? home : "/tmp");
	mkdir(cache, 0755);
	strncat(cache, "/c", cap - strlen(cache) - 1);
	mkdir(cache, 0755);
}

/* --target: the runtime for that platform, compiled once and cached. The host's is build/rt.o. */
static int cross_runtime(Toolchain *tc, char *obj, size_t cap) {
	char src[PATH_MAX]; snprintf(src, sizeof src, "%s/../rt/rt.c", exe_dir);
	u32 len; char *text = read_file(src, &len);
	if (!text) { fprintf(stderr, "pomar: cannot read %s\n", src); return 1; }
	const char *flags = " -std=c99 -O2 -g -fno-omit-frame-pointer -D_GNU_SOURCE";  /* the Makefile's, for build/rt.o */
	u64 h = fnv64(text, len, 1469598103934665603ull);
	h = fnv64(tc->cc, strlen(tc->cc), h); h = fnv64(flags, strlen(flags), h);
	free(text);
	char cache[PATH_MAX]; c_cache_dir(cache, sizeof cache);
	snprintf(obj, cap, "%s/rt-%016llx.o", cache, (unsigned long long)h);
	struct stat sb;
	if (stat(obj, &sb) == 0) return 0;
	char cmd[16384];
	snprintf(cmd, sizeof cmd, "%s -c%s '%s' -o '%s.tmp' && mv '%s.tmp' '%s'", tc->cc, flags, src, obj, obj, obj);
	if (system(cmd) != 0) { fprintf(stderr, "pomar: compiling the runtime failed:\n  %s\n", cmd); return 1; }
	return 0;
}

/* compile every #c_source in parallel; appends the objects to objs */
static int build_c_sources(Toolchain *tc, int wasm, int release, char *objs, size_t cap) {
	char cache[PATH_MAX]; c_cache_dir(cache, sizeof cache);
	char *cmds[256]; int ncmd = 0;
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		char *mdir = dir_of(mods.v[mi].path);
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY || NX(d) != 2) continue;
			const char *only = NULL;
			char flags[4096] = "";
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) {
				const char *key = str_of(extra.v[rec + 1 + 2 * k]), *val = str_of(extra.v[rec + 2 + 2 * k]);
				size_t l = strlen(flags);
				if (!strcmp(key, "only")) only = val;
				else if (!strcmp(key, "include")) snprintf(flags + l, sizeof flags - l, tc->msvc ? " /I%s/%s" : " -I%s/%s", mdir, val);
				else if (!strcmp(key, "define")) snprintf(flags + l, sizeof flags - l, tc->msvc ? " /D%s" : " -D%s", val);
			}
			if (only && strcmp(only, target_os)) continue;
			char pattern[PATH_MAX];
			snprintf(pattern, sizeof pattern, "%s/%s", mdir, str_of(NA(d)));
			glob_t g;
			if (glob(pattern, 0, NULL, &g) != 0 || g.gl_pathc == 0) { error_at(NT(d), "no C file matches %s", pattern); continue; }
			for (size_t f = 0; f < g.gl_pathc; f++) {
				u32 len; char *src = read_file(g.gl_pathv[f], &len);
				if (!src) { error_at(NT(d), "cannot read %s", g.gl_pathv[f]); continue; }
				/* the object depends on the source, the flags, the compiler and the mode */
				const char *mode = wasm ? "wasm" : release ? "release" : "debug";
				u64 h = fnv64(src, len, 1469598103934665603ull);
				h = fnv64(flags, strlen(flags), h); h = fnv64(tc->cc, strlen(tc->cc), h); h = fnv64(mode, strlen(mode), h);
				h = fnv64(g.gl_pathv[f], strlen(g.gl_pathv[f]), h);
				free(src);
				char obj[PATH_MAX];
				snprintf(obj, sizeof obj, "%s/%016llx.o", cache, (unsigned long long)h);
				size_t l = strlen(objs);
				snprintf(objs + l, cap - l, " %s", obj);
				struct stat sb;
				if (stat(obj, &sb) == 0) continue;  /* cached */
				char cmd[16384];
				if (wasm)
					snprintf(cmd, sizeof cmd, "clang --target=wasm32 -O2 -w -ffreestanding -nostdlibinc -I%s/../rt/wasm/include%s -c '%s' -o '%s.tmp' && mv '%s.tmp' '%s'",
						exe_dir, flags, g.gl_pathv[f], obj, obj, obj);
				else if (tc->msvc)
					snprintf(cmd, sizeof cmd, "%s /nologo /c %s%s '%s' /Fo'%s'", tc->cc, release ? "/O2" : "/Od /Zi", flags, g.gl_pathv[f], obj);
				else
					snprintf(cmd, sizeof cmd, "%s -c %s -w%s '%s' -o '%s.tmp' && mv '%s.tmp' '%s'", tc->cc, release ? "-O2" : "-O0 -g", flags, g.gl_pathv[f], obj, obj, obj);
				if (ncmd < 256) cmds[ncmd++] = xstrdup(cmd);
			}
			globfree(&g);
		}
		free(mdir);
	}
	if (n_errors) return 1;
	/* one process per file, all at once */
	pid_t pids[256];
	for (int i = 0; i < ncmd; i++) {
		pids[i] = fork();
		if (pids[i] == 0) { execl("/bin/sh", "sh", "-c", cmds[i], (char *)NULL); _exit(127); }
	}
	int failed = 0;
	for (int i = 0; i < ncmd; i++) {
		int st = 0;
		waitpid(pids[i], &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { fprintf(stderr, "pomar: compiling C failed:\n  %s\n", cmds[i]); failed = 1; }
	}
	return failed;
}

/* ---- --target web: the page around the program ---- */
static int mkdirs(const char *path) {
	char p[PATH_MAX]; snprintf(p, sizeof p, "%s", path);
	for (char *q = p + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(p, 0755); *q = '/'; }
	return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1;
}
static int write_all(const char *path, const char *data, size_t n) {
	char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", path);
	char *s = strrchr(dir, '/'); if (s) { *s = 0; mkdirs(dir); }
	FILE *f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "pomar: cannot write %s\n", path); return 1; }
	int bad = fwrite(data, 1, n, f) != n;
	return fclose(f) != 0 || bad;
}
static int copy_to(const char *src, const char *dst) {
	char a[PATH_MAX], b[PATH_MAX];
	if (realpath(src, a) && realpath(dst, b) && !strcmp(a, b)) return 0;
	u32 n; char *d = read_file(src, &n);
	if (!d) { fprintf(stderr, "pomar: cannot read %s\n", src); return 1; }
	int r = write_all(dst, d, n);
	free(d);
	return r;
}

/* a --preload path, and the files under it: the program opens them by these paths */
typedef struct { char **v; u32 n, cap; } StrList;
static void list_push(StrList *l, const char *s) {
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 16; l->v = xrealloc(l->v, l->cap * sizeof *l->v); }
	l->v[l->n++] = xstrdup(s);
}
static int preload_walk(const char *path, StrList *out) {
	struct stat st;
	if (stat(path, &st) != 0) { fprintf(stderr, "pomar: --preload %s: no such file or directory\n", path); return 1; }
	if (!S_ISDIR(st.st_mode)) { list_push(out, path); return 0; }
	DIR *d = opendir(path);
	if (!d) { fprintf(stderr, "pomar: cannot open directory %s\n", path); return 1; }
	StrList names = {0};
	struct dirent *e;
	while ((e = readdir(d))) if (e->d_name[0] != '.') list_push(&names, e->d_name);
	closedir(d);
	qsort(names.v, names.n, sizeof *names.v, cmp_str);
	int bad = 0;
	for (u32 i = 0; i < names.n; i++) {
		char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", path, names.v[i]);
		bad |= preload_walk(p, out);
	}
	return bad;
}

/* a JSON string, safe inside a <script> */
static void json_str(char *out, size_t cap, const char *s) {
	size_t k = 0;
	out[k++] = '"';
	for (; *s && k + 8 < cap; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { out[k++] = '\\'; out[k++] = (char)c; }
		else if (c < 0x20 || c == '<' || c == '>' || c == '&') k += (size_t)snprintf(out + k, cap - k, "\\u%04x", c);
		else out[k++] = (char)c;
	}
	out[k++] = '"'; out[k] = 0;
}

/* outdir/pomar.js (core.mjs, then web.mjs), libs.js and the modules it imports, index.html, and the preloaded files */
static int write_web(const char *outdir, const char *name, char **preloads, int npre) {
	char src[PATH_MAX], dst[PATH_MAX];
	u32 n1, n2;
	snprintf(src, sizeof src, "%s/../rt/wasm/core.mjs", exe_dir); char *core = read_file(src, &n1);
	snprintf(src, sizeof src, "%s/../rt/wasm/web.mjs", exe_dir); char *web = read_file(src, &n2);
	if (!core || !web) { fprintf(stderr, "pomar: cannot read the web runtime in %s/../rt/wasm\n", exe_dir); return 1; }
	char *js = xrealloc(NULL, (size_t)n1 + n2 + 1);
	memcpy(js, core, n1); memcpy(js + n1, web, n2);
	snprintf(dst, sizeof dst, "%s/pomar.js", outdir);
	if (write_all(dst, js, (size_t)n1 + n2)) return 1;
	/* libs.js, and every relative module it imports */
	snprintf(src, sizeof src, "%s/../rt/wasm/libs.js", exe_dir);
	u32 nl; char *libs = read_file(src, &nl);
	if (!libs) { fprintf(stderr, "pomar: cannot read %s\n", src); return 1; }
	snprintf(dst, sizeof dst, "%s/libs.js", outdir);
	if (write_all(dst, libs, nl)) return 1;
	for (char *p = libs; (p = strstr(p, "./")); p += 2) {
		char q = p[-1];
		if (p == libs || (q != '\'' && q != '"')) continue;
		char *e = strchr(p, q);
		if (!e || e - p > 200 || memchr(p, '\n', (size_t)(e - p))) continue;
		char mod[256]; snprintf(mod, sizeof mod, "%.*s", (int)(e - p), p);
		snprintf(src, sizeof src, "%s/../rt/wasm/%s", exe_dir, mod + 2);
		snprintf(dst, sizeof dst, "%s/%s", outdir, mod + 2);
		if (copy_to(src, dst)) return 1;
	}
	StrList files = {0};
	for (int i = 0; i < npre; i++) {
		char p[PATH_MAX]; snprintf(p, sizeof p, "%s", preloads[i]);
		while (!strncmp(p, "./", 2)) memmove(p, p + 2, strlen(p + 2) + 1);
		size_t l = strlen(p);
		while (l > 1 && p[l - 1] == '/') p[--l] = 0;
		/* the page serves them from outdir under the same path, so it must stay inside */
		if (p[0] == '/' || !strcmp(p, "..") || !strncmp(p, "../", 3) || strstr(p, "/../") || (l >= 3 && !strcmp(p + l - 3, "/.."))) {
			fprintf(stderr, "pomar: --preload %s: give a path inside the current directory\n", preloads[i]); return 1;
		}
		if (preload_walk(p, &files)) return 1;
	}
	size_t cap = 4096; for (u32 i = 0; i < files.n; i++) cap += strlen(files.v[i]) * 6 + 4;
	char *list = xcalloc(cap); size_t k = 0;
	for (u32 i = 0; i < files.n; i++) {
		snprintf(dst, sizeof dst, "%s/%s", outdir, files.v[i]);
		if (copy_to(files.v[i], dst)) return 1;
		char j[PATH_MAX * 6 + 4]; json_str(j, sizeof j, files.v[i]);
		k += (size_t)snprintf(list + k, cap - k, "%s%s", i ? ", " : "", j);
	}
	char wasm[PATH_MAX], wj[PATH_MAX * 6 + 4];
	snprintf(wasm, sizeof wasm, "%s.wasm", name); json_str(wj, sizeof wj, wasm);
	char *html = xcalloc(cap + 4096);
	int hn = snprintf(html, cap + 4096,
		"<!doctype html>\n<html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
		"<title>%s</title>\n"
		"<style>html, body { margin: 0; height: 100%%; overflow: hidden; background: #000; }\n"
		"canvas { display: block; width: 100vw; height: 100vh; outline: none; touch-action: none; }\n"
		"#panic { display: none; position: fixed; inset: 0; margin: 0; padding: 16px; overflow: auto; background: #200; color: #f88; font: 14px/1.4 monospace; white-space: pre-wrap; }</style>\n"
		"</head><body><canvas tabindex=\"0\"></canvas><pre id=\"panic\"></pre>\n"
		"<script type=\"module\">import { run } from './pomar.js'; run({ wasm: %s, preload: [%s] });</script>\n"
		"</body></html>\n", name, wj, list);
	snprintf(dst, sizeof dst, "%s/index.html", outdir);
	return write_all(dst, html, (size_t)hn);
}

static double now_ms(void);

/* In a forked child: run the program av[0] with av[1..]. wasm: under node; another machine's
   program: under wine or qemu. Never returns. */
static void exec_program(char **av, int wasm, const Target *cross) {
	int argc = 0; while (av[argc]) argc++;
	if (wasm) {
		char host[4200]; snprintf(host, sizeof host, "%s/../rt/wasm/host.mjs", exe_dir);
		char **nav = xcalloc(sizeof(char *) * (size_t)(argc + 4));
		/* the program's recursion uses V8's stack; give it most of the 8 MB main thread */
		int j = 0; nav[j++] = "node"; nav[j++] = "--stack-size=7800"; nav[j++] = host;
		for (int i = 0; av[i]; i++) nav[j++] = av[i];
		execvp("node", nav); perror("exec node"); _exit(127);
	}
	if (cross) {
		const char *runner = cross->tos == TYG_OS_WINDOWS ? "wine" : cross->arch == TYG_ARCH_ARM64 ? "qemu-aarch64" : "qemu-x86_64";
		char **nav = xcalloc(sizeof(char *) * (size_t)(argc + 3));
		int j = 0; nav[j++] = (char *)runner;
		for (int i = 0; av[i]; i++) nav[j++] = av[i];
		execvp(runner, nav); fprintf(stderr, "pomar: running a %s program needs %s: ", cross->name, runner); perror(""); _exit(127);
	}
	execv(av[0], av); perror("exec"); _exit(127);
}

/* ---- pomar test ---- */

/* the module prefixes (a path without .pmr or suffixes) under dir that have a _test file for this OS, in name order */
static void find_test_modules(const char *dir, StrList *out) {
	DIR *d = opendir(dir);
	if (!d) { fprintf(stderr, "pomar: cannot open directory %s\n", dir); exit(1); }
	StrList names = {0};
	struct dirent *e;
	while ((e = readdir(d))) if (e->d_name[0] != '.') list_push(&names, e->d_name);
	closedir(d);
	qsort(names.v, names.n, sizeof *names.v, cmp_str);
	for (u32 i = 0; i < names.n; i++) {
		char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", dir, names.v[i]);
		struct stat st;
		if (stat(path, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) { find_test_modules(path, out); continue; }
		size_t l = strlen(names.v[i]);
		if (l <= 9 || strcmp(names.v[i] + l - 9, "_test.pmr")) continue;
		size_t bl = l - 9; const char *os = os_suffix(names.v[i], bl, &bl);   /* foo_linux_test.pmr is foo's */
		if (os && !os_matches(os)) continue;
		path[strlen(dir) + 1 + bl] = 0;
		int seen = 0;
		for (u32 k = 0; k < out->n; k++) seen |= !strcmp(out->v[k], path);
		if (!seen) list_push(out, path);
	}
}

/* Runs each test in a process of its own, output captured. Go-style report; returns the exit code. */
static int run_tests(const char *exe, int wasm, const Target *cross, char **ids, char **names, u32 n, const char *filter, int verbose) {
	u32 passed = 0, failed = 0;
	for (u32 t = 0; t < n; t++) {
		if (filter && !strstr(ids[t], filter)) continue;
		char tmpl[] = "/tmp/pomar-testout-XXXXXX";
		int fd = mkstemp(tmpl);
		if (fd < 0) { perror("pomar: mkstemp"); return 1; }
		char *av[3] = {(char *)exe, ids[t], NULL};
		fflush(stdout);
		double t0 = now_ms();
		pid_t pid = fork();
		if (pid == 0) {
			int nul = open("/dev/null", O_RDONLY);
			if (nul >= 0) dup2(nul, 0);
			dup2(fd, 1); dup2(fd, 2); close(fd);
			exec_program(av, wasm, cross);
		}
		int status = 0;
		waitpid(pid, &status, 0);
		double secs = (now_ms() - t0) / 1000.0;
		off_t len = lseek(fd, 0, SEEK_END);
		lseek(fd, 0, SEEK_SET);
		char *out = xcalloc((size_t)len + 1);
		if (read(fd, out, (size_t)len) != len) len = 0;
		out[len > 0 ? len : 0] = 0;
		close(fd); unlink(tmpl);
		int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
		if (ok) { passed++; printf("ok    %s\n", names[t]); }
		else { failed++; printf("FAIL  %s  (%.2fs)\n", names[t], secs); }
		if (!ok || verbose) {
			for (char *line = out; *line;) {
				char *nl = strchr(line, '\n');
				printf("    %.*s\n", (int)(nl ? nl - line : (long)strlen(line)), line);
				if (!nl) break;
				line = nl + 1;
			}
		}
		if (!ok && WIFSIGNALED(status)) printf("    killed by signal %d\n", WTERMSIG(status));
		else if (!ok && WEXITSTATUS(status) != 101) printf("    exit status %d\n", WEXITSTATUS(status));   /* 101 is a panic, which printed itself */
		free(out);
	}
	printf("%u passed, %u failed\n", passed, failed);
	return failed ? 1 : 0;
}

static double now_ms(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0; }

static void usage(void) {
	fprintf(stderr,
		"usage: pomar build file.pmr|dir [-o out] [--release] [--stack-trace|--no-stack-trace] [--cc[=compiler]] [--emit-c] [--target name] [--preload path] [--flag name] [--quiet]\n"
		"         --release      tinygen's C through the C compiler at -O2\n"
		"         --stack-trace  panics print the call chain (the default in debug builds; free until a panic on native, a few instructions per call on wasm)\n"
		"         --no-stack-trace  no call chain (the default with --release)\n"
		"         --cc[=name]    tinygen's C through a C compiler instead of tinygen's own object (CC, or cc)\n"
		"         --emit-c       also keep the generated C file next to the output\n"
		"         -j n           code generator threads (default: by program size)\n"
		"         --target name  wasm (clang, runs under node), web, or linux-x64, linux-arm64, macos-x64, macos-arm64,\n"
		"                        windows-x64: built and linked by zig cc when it is not this machine\n"
		"         --target web   -o names a folder: name.wasm, pomar.js, index.html (default name-web)\n"
		"         --preload p    with --target web: the page fetches file or folder p before main, for std/os\n"
		"         --flag name    build::flag(\"name\") is true (std/build); repeatable\n"
		"       pomar run file.pmr [-- args...]\n"
		"       pomar test dir|file.pmr [--run substr] [-v] [--list] [build flags]   run the test_ fns of the _test files\n"
		"       pomar check file.pmr [--os linux|macos|windows|wasm]   check the files of another OS\n"
		"       pomar fmt [--check] [file.pmr|dir ...]   format in place (default: .); --stdin formats standard input\n");
	exit(2);
}

int main(int argc, char **argv) {
	ssize_t n = readlink("/proc/self/exe", exe_dir, sizeof exe_dir - 1);
	if (n > 0) { exe_dir[n] = 0; char *s = strrchr(exe_dir, '/'); if (s) *s = 0; } else strcpy(exe_dir, ".");
	const char *env_std = getenv("POMAR_STD");
	if (env_std) snprintf(std_dir, sizeof std_dir, "%s", env_std);
	else snprintf(std_dir, sizeof std_dir, "%s/../std", exe_dir);
	const char *env_vendor = getenv("POMAR_VENDOR");
	if (env_vendor) snprintf(vendor_dir, sizeof vendor_dir, "%s", env_vendor);
	else snprintf(vendor_dir, sizeof vendor_dir, "%s/../vendor", exe_dir);

	if (argc >= 2 && !strcmp(argv[1], "fmt")) return fmt_main(argc - 2, argv + 2);
	if (argc < 3) usage();
	const char *cmd = argv[1];
	const char *file = argv[2];
	char project_name[PATH_MAX] = "";
	const char *out = NULL;
	int emit_c = 0, timing = 1, run_args = argc, wasm = 0, web = 0, release = 0, use_cc = 0, jobs = 0, trace = -1;
	char **preloads = xcalloc(sizeof(char *) * (size_t)argc); int npre = 0;
	const char *os_flag = NULL;
	const char *cc_name = getenv("CC");
	const Target *tgt = NULL;
	const char *run_filter = NULL;
	int verbose = 0, list_only = 0;
	int cc_given = 0;  /* --cc=name: used for a --target build too, instead of zig cc */
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "--emit-c")) emit_c = 1;
		else if (!strcmp(argv[i], "--time")) timing = 1;
		else if (!strcmp(argv[i], "--quiet")) timing = 0;
		else if (!strcmp(argv[i], "--release")) release = 1;
		else if (!strcmp(argv[i], "--stack-trace")) trace = 1;
		else if (!strcmp(argv[i], "--no-stack-trace")) trace = 0;
		else if (!strcmp(argv[i], "-j") && i + 1 < argc) jobs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cc")) use_cc = 1;
		else if (!strncmp(argv[i], "--cc=", 5)) { use_cc = 1; cc_name = argv[i] + 5; cc_given = 1; }
		else if (!strcmp(argv[i], "--target") && i + 1 < argc) {
			const char *t = argv[++i];
			size_t k = 0, nt = sizeof targets / sizeof targets[0];
			if (!strcmp(t, "wasm")) { wasm = 1; continue; }
			if (!strcmp(t, "web")) { wasm = web = 1; continue; }
			while (k < nt && strcmp(targets[k].name, t)) k++;
			if (k == nt) {
				fprintf(stderr, "pomar: unknown target %s; the targets are wasm, web", t);
				for (k = 0; k < nt; k++) fprintf(stderr, ", %s", targets[k].name);
				fprintf(stderr, "\n");
				return 2;
			}
			tgt = &targets[k];
		}
		else if (!strcmp(argv[i], "--preload") && i + 1 < argc) preloads[npre++] = argv[++i];
		else if (!strcmp(argv[i], "--flag") && i + 1 < argc) { build_flags = xrealloc(build_flags, sizeof(char *) * (n_build_flags + 1)); build_flags[n_build_flags++] = argv[++i]; }
		else if (!strcmp(argv[i], "--os") && i + 1 < argc) os_flag = argv[++i];
		else if (!strcmp(argv[i], "--run") && i + 1 < argc) run_filter = argv[++i];
		else if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (!strcmp(argv[i], "--list")) list_only = 1;
		else if (!strcmp(argv[i], "--")) { run_args = i + 1; break; }
		else usage();
	}
	int is_run = !strcmp(cmd, "run"), is_check = !strcmp(cmd, "check"), is_testcmd = !strcmp(cmd, "test");
	if (!is_run && !is_check && !is_testcmd && strcmp(cmd, "build")) usage();
	if (!is_testcmd && (run_filter || verbose || list_only)) { fprintf(stderr, "pomar: --run, -v and --list are for pomar test\n"); return 2; }
	if (is_testcmd && web) { fprintf(stderr, "pomar: pomar test does not run for --target web\n"); return 2; }
	test_build = is_testcmd;
	if (is_testcmd) timing = 0;   /* the report is the output; --time brings the build line back */
	if (npre && !web) { fprintf(stderr, "pomar: --preload is for --target web\n"); return 2; }
	/* a --target that is this machine builds like no --target at all */
	target_os = HOST_OS;
	const Target *cross = NULL;
	if (tgt && !wasm) {
		tyg_target host = tyg_host_target();
		target_os = tgt->os;
		if (tgt->arch != host.arch || tgt->tos != host.os) cross = tgt;
	}
	if (cross) {
		gen_arch = cross->arch; gen_os = cross->tos;
		gen_dwarf = cross->tos == TYG_OS_WINDOWS;  /* zig links with MinGW's lld, which reads DWARF, not CodeView */
		if ((is_run || is_testcmd) && cross->tos == TYG_OS_DARWIN) { fprintf(stderr, "pomar: a %s program can't run on this machine; pomar build it and copy it to a Mac\n", cross->name); return 1; }
	}
	if (os_flag) {
		if (!is_check) { fprintf(stderr, "pomar: --os is for pomar check: a build is for its --target\n"); return 2; }
		if (strcmp(os_flag, "linux") && strcmp(os_flag, "macos") && strcmp(os_flag, "windows") && strcmp(os_flag, "wasm")) {
			fprintf(stderr, "pomar: --os takes linux, macos, windows or wasm\n"); return 2;
		}
		files_os = os_flag;
	} else files_os = wasm ? "wasm" : target_os;
	build_release = release; build_wasm = wasm;
	build_arch = cross ? cross->arch : tyg_host_target().arch;
	struct stat sb;
	StrList test_mods = {0};
	const char *test_root = NULL;
	if (stat(file, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		/* a directory: the output is named after it, like go build */
		char real[PATH_MAX];
		if (!realpath(file, real)) snprintf(real, sizeof real, "%s", file);
		const char *b = strrchr(real, '/');
		snprintf(project_name, sizeof project_name, "%s", b && b[1] ? b + 1 : "main");
		if (is_testcmd) {
			find_test_modules(file, &test_mods);
			if (!test_mods.n) { fprintf(stderr, "pomar: no _test.pmr file in %s\n", file); return 1; }
			test_root = file;
			char first[PATH_MAX]; snprintf(first, sizeof first, "%s.pmr", test_mods.v[0]);
			file = xstrdup(first);
		} else file = find_main(file);
	}

	double t0 = now_ms();
	types_init();
	char *root_dir = test_root ? xstrdup(test_root) : dir_of(file);
	{	/* the main file is one file of its module: x_linux.pmr builds module x; x_test.pmr is x's in pomar test */
		const char *b = strrchr(file, '/'); b = b ? b + 1 : file;
		size_t fl = strlen(file), bl;
		if (fl > 4 && !strcmp(file + fl - 4, ".pmr")) {
			size_t nl = strlen(b) - 4;
			int is_tf = nl > 5 && !memcmp(b + nl - 5, "_test", 5);
			if (is_tf && !test_build) { fprintf(stderr, "pomar: %s is a test file: pomar test builds and runs it\n", file); return 1; }
			if (is_tf) nl -= 5;
			const char *os = os_suffix(b, nl, &bl);
			if (os && !os_matches(os)) { fprintf(stderr, "pomar: %s is a file for %s, and this build is for %s\n", file, os, files_os); return 1; }
			char prefix[8192]; snprintf(prefix, sizeof prefix, "%.*s", (int)(b - file + (os ? bl : nl)), file);
			test_load = test_build;
			load_module(prefix, NULL, NONE, NONE);
		} else load_module(NULL, file, NONE, NONE);
		for (u32 i = 1; i < test_mods.n; i++) load_module(test_mods.v[i], NULL, NONE, NONE);
		test_load = 0;
	}
	{	/* the prelude: std/str.pmr, array.pmr, map.pmr and string.pmr declare Str, Array, Map and String and their functions, std/core.pmr the free ones; all are in every program */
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
	load_imports(root_dir);
	double t1 = now_ms();
	if (n_errors) return 1;
	if (is_testcmd) {
		int any = 0;
		for (u32 m = 0; m < mods.n; m++) any |= mods.v[m].is_test;
		if (!any) { fprintf(stderr, "pomar: no _test.pmr file for %s\n", file); return 1; }
	}
	u8 *state = xcalloc(mods.n);
	for (u32 m = 0; m < mods.n; m++) if (mods.v[m].unit == m && !visit(m, state, &module_init_order)) break;
	if (n_errors) return 1;
	check_program();
	if (wasm && !n_errors && !is_check) check_wasm_ffi();
	for (u32 i = 0; i < n_build_flags && !n_errors; i++) {
		StrId f = intern(build_flags[i], (u32)strlen(build_flags[i]));
		u32 k = 0;
		while (k < build_flags_asked.n && build_flags_asked.v[k] != f) k++;
		if (k == build_flags_asked.n) fprintf(stderr, "pomar: warning: --flag %s, and no build::flag(\"%s\") asks for it\n", build_flags[i], build_flags[i]);
	}
	double t2 = now_ms();
	if (n_errors) return 1;
	/* the tests: "module.test_name" is what the binary is asked for; the name shown drops the module unless another test has the same name */
	char **test_ids = NULL, **test_names = NULL;
	if (is_testcmd) {
		test_ids = xcalloc(sizeof(char *) * (test_decls.n + 1)); test_names = xcalloc(sizeof(char *) * (test_decls.n + 1));
		for (u32 k = 0; k < test_decls.n; k++) {
			Decl *dd = &decls.v[test_decls.v[k]];
			char id[1024]; snprintf(id, sizeof id, "%s.%s", str_of(mods.v[dd->mod].name), str_of(dd->name));
			test_ids[k] = xstrdup(id);
			int dup = 0;
			for (u32 j = 0; j < test_decls.n; j++) dup |= j != k && decls.v[test_decls.v[j]].name == dd->name;
			test_names[k] = dup ? test_ids[k] : (char *)str_of(dd->name);
		}
		if (list_only) { for (u32 k = 0; k < test_decls.n; k++) puts(test_ids[k]); return 0; }
	}
	if (is_check) {
		if (timing) fprintf(stderr, "pomar: parse %.1f ms, check %.1f ms, total %.1f ms (%u lines, %u modules)\n", t1 - t0, t2 - t1, t2 - t0, total_lines(), mods.n);
		return 0;
	}

	char exe[4096], obj[4096];
	const char *ext = wasm ? ".wasm" : !strcmp(target_os, "windows") ? ".exe" : "";
	if (out) snprintf(exe, sizeof exe, "%s", out);
	else if (is_testcmd) {
		const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
		const char *nm = project_name[0] ? project_name : base;
		int nl = project_name[0] ? (int)strlen(nm) : (int)strlen(nm) - 4;   /* a file's name without .pmr */
		snprintf(exe, sizeof exe, "/tmp/pomar-test-%d-%.*s%s", (int)getpid(), nl, nm, ext);
	}
	else if (project_name[0]) {
		if (is_run) snprintf(exe, sizeof exe, "/tmp/pomar-run-%d-%s%s", (int)getpid(), project_name, ext);
		else snprintf(exe, sizeof exe, "%s%s", project_name, ext);
	} else {
		const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
		const char *dot = strrchr(base, '.');
		if (is_run) snprintf(exe, sizeof exe, "/tmp/pomar-run-%d-%.*s%s", (int)getpid(), dot ? (int)(dot - base) : (int)strlen(base), base, ext);
		else snprintf(exe, sizeof exe, "%.*s%s", dot ? (int)(dot - file) : (int)strlen(file), file, ext);
	}
	/* --target web: exe is outdir/name.wasm, the page goes beside it */
	char webdir[4096] = "", webname[512] = "";
	if (web) {
		if (project_name[0]) snprintf(webname, sizeof webname, "%s", project_name);
		else {
			const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
			const char *dot = strrchr(base, '.');
			snprintf(webname, sizeof webname, "%.*s", dot ? (int)(dot - base) : (int)strlen(base), base);
		}
		if (out) snprintf(webdir, sizeof webdir, "%s", out); else snprintf(webdir, sizeof webdir, "%s-web", webname);
		size_t l = strlen(webdir);
		while (l > 1 && webdir[l - 1] == '/') webdir[--l] = 0;
		if (mkdirs(webdir)) { fprintf(stderr, "pomar: cannot create %s\n", webdir); return 1; }
		snprintf(exe, sizeof exe, "%s/%s.wasm", webdir, webname);
	}
	/* the objects come from tinygen directly, or from tinygen's C through a C compiler */
	int via_c = use_cc || release || emit_c || wasm;
	char gen_out[16384];
	gen_release = release;
	gen_trace = trace >= 0 ? trace : !release;   /* panics print the call chain: on in debug, off in release */
	gen_shadow = gen_trace && wasm;              /* wasm keeps a shadow stack; native walks the frame pointers at panic time */
	gen_trace_slots = 65536;                     /* the size of the runtime's frame array under wasm */
	if (gen_program(exe, via_c, wasm ? 1 : jobs, gen_out, sizeof gen_out)) return 1;
	double t3 = now_ms();

	Toolchain tc;
	if (cross && !cc_given) {  /* zig links with its own lld; its -O0 turns on UBSan, which cc does not */
		memset(&tc, 0, sizeof tc);
		snprintf(tc.cc, sizeof tc.cc, "zig cc -target %s -fno-sanitize=undefined", cross->zig);
	} else tc = toolchain(cc_name);
	/* Linux raises the stack limit at start for the trace's deep recursion; Windows sets it at link time */
	if (!strcmp(target_os, "windows") && gen_trace && !wasm && !tc.msvc) strncat(tc.ld, " -Wl,--stack,268435456", sizeof tc.ld - strlen(tc.ld) - 1);
	/* the panic-time walk needs frame pointers, no tail calls, and a DWARF 4 line table (the C
	   compiler's, from tinygen's #line); inlining by -O2 still merges frames */
	const char *tflags = gen_trace && !wasm && !tc.msvc ? " -g -gdwarf-4 -fno-omit-frame-pointer -fno-optimize-sibling-calls" : "";
	char libs[8192] = "";
	if (collect_libraries(&tc, wasm, libs, sizeof libs)) return 1;
	char cobjs[8192] = "";
	double tc0 = now_ms();
	if (build_c_sources(&tc, wasm, release, cobjs, sizeof cobjs)) return 1;
	char rt_obj[PATH_MAX]; snprintf(rt_obj, sizeof rt_obj, "%s/rt.o", exe_dir);
	if (cross && !release && cross_runtime(&tc, rt_obj, sizeof rt_obj)) return 1;
	double tc1 = now_ms();
	/* the module's C objects link before the libraries they may need */
	{ char both[16384]; snprintf(both, sizeof both, "%s%s", cobjs, libs); snprintf(libs, sizeof libs, "%s", both); }

	/* the generated files, one per code generator thread */
	char *gfiles[16]; int ngf = 0;
	for (char *p = strtok(gen_out, " "); p && ngf < 16; p = strtok(NULL, " ")) gfiles[ngf++] = xstrdup(p);
	char objs[16384] = "";
	int rc = 0;
	if (via_c && !wasm) {
		/* compile the C files in parallel, then link */
		pid_t pids[16];
		for (int k = 0; k < ngf; k++) {
			char cmd[16384];
			if (tc.msvc) snprintf(cmd, sizeof cmd, "%s /nologo /c /w %s '%s' /Fo'%s.o'", tc.cc, release ? "/O2" : "/Od /Zi", gfiles[k], gfiles[k]);
			else snprintf(cmd, sizeof cmd, "%s -c -w %s%s '%s' -o '%s.o'", tc.cc, release ? "-O2" : "-O0 -g", tflags, gfiles[k], gfiles[k]);
			pids[k] = fork();
			if (pids[k] == 0) {
				if (gen_trace) repeat_line_directives(gfiles[k]);
				execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127);
			}
			size_t l = strlen(objs);
			snprintf(objs + l, sizeof objs - l, " '%s.o'", gfiles[k]);
		}
		for (int k = 0; k < ngf; k++) { int st = 0; waitpid(pids[k], &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st)) rc = 1; }
	} else for (int k = 0; k < ngf; k++) { size_t l = strlen(objs); snprintf(objs + l, sizeof objs - l, " '%s'", gfiles[k]); }
	char cmdline[32768];
	if (rc) snprintf(cmdline, sizeof cmdline, "(C compile of the generated files)");
	else if (wasm) {
		/* tinygen writes x86-64 C; the code only assumes 8-byte pointer slots, which wasm32 code reads as uintptr_t */
		snprintf(cmdline, sizeof cmdline,
			"clang --target=wasm32 -O2 -w -ffreestanding -nostdlibinc -D__x86_64__ -I%s/../rt/wasm/include -c %s -o %s.o && "
			"clang --target=wasm32 -nostdlib -Wl,--no-entry -Wl,--allow-undefined -Wl,--export=pmr_start -Wl,--max-memory=4294967296 "
			"-Wl,-z,stack-size=8388608 %s.o %s/rt_wasm.o%s -o %s && rm -f %s.o",
			exe_dir, gfiles[0], gfiles[0], gfiles[0], exe_dir, cobjs, exe, gfiles[0]);
		rc = system(cmdline);
	} else {
		/* release links the runtime compiled at -O2 with the program; otherwise the prebuilt one */
		if (tc.msvc) snprintf(cmdline, sizeof cmdline, "%s /nologo %s %s/../rt/rt.c /Fe:%s /link%s", tc.cc, objs, exe_dir, exe, libs);
		else if (release) snprintf(cmdline, sizeof cmdline, "%s%s -O2 -w -DPMR_RELEASE%s%s %s %s/../rt/rt.c -lm -lpthread%s -o %s", tc.cc, tc.ld, gen_trace ? " -DPMR_TRACE" : "", tflags, objs, exe_dir, libs, exe);
		else snprintf(cmdline, sizeof cmdline, "%s%s %s %s -lm -lpthread%s -o %s", tc.cc, tc.ld, objs, rt_obj, libs, exe);
		rc = system(cmdline);
	}
	double t4 = now_ms();
	if (timing && tc1 - tc0 > 0.5) fprintf(stderr, "pomar: C sources %.1f ms\n", tc1 - tc0);
	if (timing) fprintf(stderr, "pomar: parse %.1f ms, check %.1f ms, codegen %.1f ms (%d thread%s), %s %.1f ms, total %.1f ms (%u lines, %u modules%s)\n",
		t1 - t0, t2 - t1, t3 - t2, ngf, ngf == 1 ? "" : "s", via_c ? "c compile and link" : "link", t4 - t3, t4 - t0, total_lines(), mods.n,
		release ? ", release" : via_c && !wasm ? ", via C" : "");
	if (rc != 0) { fprintf(stderr, "pomar: %s failed:\n  %s\n", via_c ? "the C compile or link" : "link", cmdline); return 1; }
	for (int k = 0; k < ngf; k++) {
		if (!emit_c) remove(gfiles[k]);
		if (via_c && !wasm) { char o[4200]; snprintf(o, sizeof o, "%s.o", gfiles[k]); remove(o); }
	}
	if (web) {
		if (write_web(webdir, webname, preloads, npre)) return 1;
		if (is_run) printf("built %s/index.html; serve the folder and open it, e.g. python3 -m http.server -d %s\n", webdir, webdir);
		return 0;
	}
	if (is_testcmd) {
		int code = run_tests(exe, wasm, cross, test_ids, test_names, test_decls.n, run_filter, verbose);
		if (!out) remove(exe);
		return code;
	}
	if (is_run) {
		char **av = xcalloc(sizeof(char *) * (size_t)(argc + 2));
		int k = 0;
		av[k++] = exe;
		for (int i = run_args; i < argc; i++) av[k++] = argv[i];
		av[k] = NULL;
		fflush(stdout);
		pid_t pid = fork();
		if (pid == 0) exec_program(av, wasm, cross);
		int status = 0;
		waitpid(pid, &status, 0);
		remove(exe);
		if (WIFEXITED(status)) return WEXITSTATUS(status);
		return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
	}
	return 0;
}
