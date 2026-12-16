/* Loading a program: the files of each module, the imports they name, the prelude, the import order,
   and the build constants #build reads. */
#include "load.h"
#include "os.h"
#include <errno.h>
#ifndef _MSC_VER
#include <unistd.h>
#endif

VecModule mods;
u32 prelude_mem_mod = NONE, prelude_op_mod = NONE;
VecU32 module_init_order;
char std_dir[4096], vendor_dir[4096];
const char *files_os = HOST_OS;
int module_tests;
int load_tests;
int load_lenient;
int build_release, build_wasm, build_memtrace;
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
	/* the new text first: when the memory is full (xoom_bail) the overlay still holds the old one whole */
	char *copy = xrealloc(NULL, (size_t)len + 1); memcpy(copy, text, len); copy[len] = 0;
	Overlay *o = &overlays.v[i];
	free(o->text);
	o->text = copy;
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
	return xread_file(path, len);
}

char *dir_of(const char *p) {
	const char *s = strrchr(p, '/');
	if (!s) return xstrdup(".");
	char *d = xrealloc(NULL, (size_t)(s - p) + 1); memcpy(d, p, (size_t)(s - p)); d[s - p] = 0;
	return d;
}
/* dir_of into the caller's buffer */
static void folder_of(const char *p, char *out, size_t cap) {
	const char *s = strrchr(p, '/');
	if (s == p) snprintf(out, cap, "/");
	else if (s) snprintf(out, cap, "%.*s", (int)(s - p), p); else snprintf(out, cap, ".");
}

/* name_linux, name_android, name_macos, name_windows, name_wasm, name_unix: the OS the suffix names,
   and the length of name; NULL for a plain module name */
const char *os_suffix(const char *name, size_t len, size_t *base_len) {
	static const char *oses[] = {"linux", "android", "macos", "windows", "wasm", "unix"};
	for (int i = 0; i < 6; i++) {
		size_t l = strlen(oses[i]);
		if (len > l + 1 && name[len - l - 1] == '_' && !memcmp(name + len - l, oses[i], l)) { *base_len = len - l - 1; return oses[i]; }
	}
	return NULL;
}
int is_unix(const char *os) { return !strcmp(os, "linux") || !strcmp(os, "android") || !strcmp(os, "macos"); }
/* Android is a Linux, as in Go: a build for it takes the _linux files too, unless an _android file
   beside one replaces it (os_file) */
int os_matches(const char *os) {
	return !strcmp(os, files_os) || (!strcmp(os, "unix") && is_unix(files_os)) || (!strcmp(os, "linux") && !strcmp(files_os, "android"));
}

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
	/* the result is never longer than p, and each segment moves left or stays: written in place */
	char *w = p + abs;
	for (int i = 0; i < n; i++) {
		size_t len = strlen(seg[i]);
		if (i) *w++ = '/';
		memmove(w, seg[i], len); w += len;
	}
	if (w == p) *w++ = '.';
	*w = 0;
}

void load_fail(const char *fmt, ...) {
	char buf[8192];
	va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	if (diag_collect) error_at(NONE, "%s", buf);
	else { phase_break(); fprintf(stderr, "pomar: %s\n", buf); n_errors++; n_errors_shown++; }
}

/* ---- modules ---- */

/* Canonical path hash to the first unit in its collision chain. Paths stay out of the name interner. */
static U32Map real_keys;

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
		if (sl && !strncmp(path, std_dir, sl) && path[sl] == '/' && !strchr(path + sl + 1, '/')) { m.is_std = 1; m.std_name = m.name; }
		size_t vl = strlen(vendor_dir);
		m.quiet_lints = (vl && !strncmp(path, vendor_dir, vl) && path[vl] == '/');
	}
	vpush(mods, m);
	u32 mi = mods.n - 1;
	if (mods.n > 65000) fatal("too many modules");
	parse_loaded_file(mi);
	return mi;
}

/* one file of a module; -1 when it cannot be read */
static int load_file(const char *path, StrId import_path, u32 unit, StrId name) {
	u32 len;
	ZONE("read file", NULL);
	char *src = read_file(path, &len);
	ZONE_END();
	if (!src) return -1;
	return (int)add_file(path, src, len, import_path, unit, name);
}

int is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }

/* ---- per-directory facts, kept by the directory's StrId: its resolved path and its .pmr names.
   Every import asks about the same few hundred folders; load_reset forgets them, as the files may change ---- */
typedef struct {
	StrList pmrs;      /* the .pmr names, sorted; filled once listed != 0 */
	char *real;        /* the resolved path; NULL when the directory does not exist */
	u8 listed;         /* 0 not asked, 1 listed, 2 cannot be opened */
	u8 resolved;       /* 0 not asked, 1 asked */
} DirInfo;
static VEC(DirInfo *) dir_infos;   /* a pointer each: a list handed out stays valid while the vector grows */

static DirInfo *dir_info(const char *dir) {
	StrId id = intern(dir, (u32)strlen(dir));
	while (dir_infos.n <= id) vpush(dir_infos, NULL);
	if (!dir_infos.v[id]) dir_infos.v[id] = xcalloc(sizeof(DirInfo));
	return dir_infos.v[id];
}

/* the sorted .pmr names of dir (a missing directory has none); NULL when it exists but cannot be listed */
static const StrList *dir_pmr_names(const char *dir) {
	DirInfo *di = dir_info(dir);
	if (!di->listed) {
		DIR *d = opendir(dir);
		if (!d) {
			di->listed = errno == ENOENT || errno == ENOTDIR ? 1 : 2;
		} else {
			for (struct dirent *e; (e = readdir(d));) if (e->d_name[0] != '.' && is_pmr_name(e->d_name)) list_push(&di->pmrs, e->d_name);
			closedir(d);
			if (di->pmrs.n > 1) qsort(di->pmrs.v, di->pmrs.n, sizeof *di->pmrs.v, cmp_str);
			di->listed = 1;
		}
	}
	return di->listed == 1 ? &di->pmrs : NULL;
}

/* the same, for asking whether one name is there: NULL where the file system ignores case, so a
   name that differs only in case would be missed */
static const StrList *dir_pmr_names_exact(const char *dir) {
#if defined(_WIN32) || defined(__APPLE__)
	return NULL;
#else
	return dir_pmr_names(dir);
#endif
}

/* false only when names (a dir's listing) proves the file prefix+suffix is not on disk and no overlay stands for it */
static int may_exist(const StrList *names, const char *prefix, const char *suffix) {
	const char *seg = strrchr(prefix, '/'); seg = seg ? seg + 1 : prefix;
	char name[8192], path[8192];
	snprintf(name, sizeof name, "%s%s", seg, suffix);
	if (!names || name[0] == '.') return 1;
	char *key = name;
	if (names->n && bsearch(&key, names->v, names->n, sizeof *names->v, cmp_str)) return 1;
	snprintf(path, sizeof path, "%s%s", prefix, suffix);
	return overlays.n && overlay_find(path) >= 0;
}

/* key with its folder made absolute and its links resolved; key itself when the folder does not exist */
static const char *real_key_of(const char *key, char *out, size_t cap) {
	char dir[8192];
	folder_of(key, dir, sizeof dir);
	const char *slash = strrchr(key, '/'), *base = slash ? slash + 1 : key;
	DirInfo *di = dir_info(dir);
	if (!di->resolved) {
		char real[8192];
#ifdef _WIN32
		struct stat st;
		int ok = stat(dir, &st) == 0 && _fullpath(real, dir, sizeof real);
		if (ok) for (char *c = real; *c; c++) if (*c == '\\') *c = '/';
#else
		int ok = realpath(dir, real) != NULL;
#endif
		if (ok) di->real = xstrdup(real);
		di->resolved = 1;
	}
	if (!di->real) return key;
	snprintf(out, cap, "%s/%s", di->real, base);
	return out;
}

/* ---- #embed files: checked when parsed, read when the code generator first wants the bytes ---- */
VecEmbed embeds;
static pmr_mutex embed_lock = PMR_MUTEX_INIT;

u32 embed_add(const char *path) {
	/* what xread_file refuses: no regular file, too big, no read permission */
#ifdef _WIN32
	struct _stat64 st;
	if (_stat64(path, &st)) return NONE;
#else
	struct stat st;
	if (stat(path, &st)) return NONE;
#endif
	if (!S_ISREG(st.st_mode) || st.st_size < 0 || (u64)st.st_size >= UINT32_MAX || access(path, R_OK)) return NONE;
	/* one entry per file, however the path spells it; Windows has no inode numbers, only the path */
	for (u32 e = 0; e < embeds.n; e++) {
		Embed *em = &embeds.v[e];
		if (st.st_ino ? em->dev == (u64)st.st_dev && em->ino == (u64)st.st_ino : !strcmp(em->path, path)) return e;
	}
	/* the entry before the copy: a full memory jumps out of either, and load_reset frees what is listed */
	Embed em = {NULL, NULL, 0, (u64)st.st_dev, (u64)st.st_ino};
	vpush(embeds, em);
	embeds.v[embeds.n - 1].path = xstrdup(path);
	return embeds.n - 1;
}
/* the bytes and a NUL after them; the code generator's workers ask at the same time */
const char *embed_bytes(u32 e, u32 *len) {
	pmr_mutex_lock(&embed_lock);
	Embed *em = &embeds.v[e];
	if (!em->bytes && !(em->bytes = xread_file(em->path, &em->len))) fatal("#embed cannot read %s", em->path);
	pmr_mutex_unlock(&embed_lock);
	*len = em->len;
	return em->bytes;
}

static const char *last_seg(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

/* does folder dir hold a file named like itself (x/x.pmr), which makes the folder one module.
   Every import asks about the same few folders: the answer is kept by the path's StrId, 1 for no and 2 for yes */
static VEC(u8) folder_answers;
int is_folder_module(const char *dir) {
	StrId id = intern(dir, (u32)strlen(dir));
	while (folder_answers.n <= id) vpush(folder_answers, 0);
	if (!folder_answers.v[id]) {
		char p[16512]; snprintf(p, sizeof p, "%s/%s.pmr", dir, last_seg(dir));
		/* the listing rules out most folders with no stat; a hit is still checked, as x.pmr may be a folder */
		folder_answers.v[id] = may_exist(dir_pmr_names_exact(dir), p, "") && is_file(p) ? 2 : 1;
	}
	return folder_answers.v[id] == 2;
}

/* the OS suffix of prefix's file for this build: files_os, or on Android linux where prefix has no _android file */
static const char *os_file(const char *prefix) {
	if (strcmp(files_os, "android")) return files_os;
	/* x_linux.pmr and x_linux_test.pmr go together: either _android file replaces both */
	char dir[8192], path[8192];
	folder_of(prefix, dir, sizeof dir);
	const StrList *names = dir_pmr_names_exact(dir);
	snprintf(path, sizeof path, "%s_android.pmr", prefix);
	if (may_exist(names, prefix, "_android.pmr") && access(path, R_OK) == 0) return "android";
	snprintf(path, sizeof path, "%s_android_test.pmr", prefix);
	return may_exist(names, prefix, "_android_test.pmr") && access(path, R_OK) == 0 ? "android" : "linux";
}

/* The files of folder module dir, in the order they load: dir/dir.pmr, the shared files by name, the _unix
   files, the target OS's, then in a test build the _test files in the same order. Another OS's file is skipped. */
static void load_folder(const char *dir, StrId import_path, u32 unit, StrId name) {
	const char *name_of_dir = last_seg(dir);
	const StrList *names_list = dir_pmr_names(dir);
	if (!names_list) return;
	const StrList names = *names_list;
	/* rank: 0 the file named like the folder, 1 shared, 2 _unix, 3 this OS's; +4 for a _test file; -1 for another OS's */
	for (int pass = 0; pass < 8; pass++) {
		if (pass >= 4 && module_tests == MODULE_TESTS_SKIP) break;
		for (u32 i = 0; i < names.n; i++) {
			size_t l = strlen(names.v[i]) - 4, bl;
			int test = is_test_stem(names.v[i], l);
			if (test) l -= 5;
			const char *os = os_suffix(names.v[i], l, &bl);
			int rank = os ? (!strcmp(os, "unix") ? (is_unix(files_os) ? 2 : -1) : os_matches(os) ? 3 : -1)
				: l == strlen(name_of_dir) && !memcmp(names.v[i], name_of_dir, l) ? 0 : 1;
			if (rank == 3 && !strcmp(os, "linux") && strcmp(files_os, "linux")) {   /* Android's, unless an _android file replaces it */
				char stem[8192]; snprintf(stem, sizeof stem, "%s/%.*s", dir, (int)bl, names.v[i]);
				if (strcmp(os_file(stem), "linux")) rank = -1;
			}
			if (rank < 0 || rank + 4 * test != pass) continue;
			char path[8192]; snprintf(path, sizeof path, "%s/%s", dir, names.v[i]);
			int f = load_file(path, import_path, unit, name);
			if (f >= 0 && test) { mods.v[f].is_test = 1; mods.v[f].tests_run = module_tests == MODULE_TESTS_RUN; }
		}
	}
}

/* prefix+suffix as one file of a module, unless the directory listing shows it is not there: -1 when not read */
static int load_variant(const StrList *names, const char *prefix, const char *suffix, StrId import_path, u32 unit, StrId name) {
	if (!may_exist(names, prefix, suffix)) return -1;
	char path[8192]; snprintf(path, sizeof path, "%s%s", prefix, suffix);
	return load_file(path, import_path, unit, name);
}

/* The module at prefix (a path without .pmr): prefix.pmr, then prefix_unix.pmr and prefix_<os>.pmr
   for the target, and in a pomar test build prefix_test.pmr, prefix_unix_test.pmr and
   prefix_<os>_test.pmr. Or the folder prefix/, when it holds prefix/<name>.pmr: all its files are the module, and x/x names it too.
   Its files get consecutive indices; the first one is the module. A file that is not .pmr is a module on
   its own. An import (tok) of one file of a folder module is an error; the root, a test or pomar api that
   names one gets the folder's module. */
u32 load_module(const char *prefix, const char *exact, StrId import_path, u32 tok) {
	char key[8192], folder[8192] = "";
	snprintf(key, sizeof key, "%s", exact ? exact : prefix);
	norm_path(key);
	if (!exact) {
		char file[8256]; snprintf(file, sizeof file, "%s.pmr", key);
		char up[8192]; folder_of(key, up, sizeof up);
		if (is_folder_module(key)) {
			if (is_file(file)) {
				char msg[49152]; snprintf(msg, sizeof msg, "%s and %s/%s.pmr are both module %s: keep one",
					file, key, last_seg(key), import_path != NONE ? str_of(import_path) : key);
				if (tok != NONE) error_at(tok, "%s", msg); else load_fail("%s", msg);
			}
			snprintf(folder, sizeof folder, "%s", key);
		} else if (is_folder_module(up)) {
			/* x/x is the folder module x's own file: another spelling of it, not an error */
			if (tok != NONE && strcmp(last_seg(key), last_seg(up))) {
				/* the import's path without its last segment names the folder */
				const char *ip = str_of(import_path), *last = strrchr(ip, '/');
				int fl = last ? (int)(last - ip) : 0;
				error_at(tok, "%s.pmr is a file of module %.*s, import \"%.*s\"", strrchr(key, '/') ? strrchr(key, '/') + 1 : key, fl, ip, fl, ip);
			}
			snprintf(folder, sizeof folder, "%s", up);
			snprintf(key, sizeof key, "%s", up);
		}
	}
	char resolved[16448];
	const char *real_key = real_key_of(key, resolved, sizeof resolved);
	u32 hash = intern_hash(real_key, (u32)strlen(real_key));
	if (hash == NONE) hash = 0;   /* NONE marks an empty U32Map slot */
	u32 first = u32map_get(&real_keys, hash);
	for (u32 i = first; i != NONE; i = mods.v[i].real_key_next) if (!strcmp(mods.v[i].real_key, real_key)) {
		/* pomar check . loads every module first, so an import can find a test-only one already loaded */
		if (tok != NONE && mods.v[i].is_test) error_at(tok, "%s only has a _test.pmr file and cannot be imported", str_of(import_path));
		return i;
	}
	const char *base = strrchr(exact ? exact : folder[0] ? key : prefix, '/'); base = base ? base + 1 : exact ? exact : folder[0] ? key : prefix;
	const char *dot = exact ? strrchr(base, '.') : NULL;
	StrId name = intern(base, dot ? (u32)(dot - base) : (u32)strlen(base));
	u32 unit = mods.n;
	char path[8192];
	if (folder[0]) load_folder(folder, import_path, unit, name);
	else if (exact) load_file(exact, import_path, unit, name);
	else {
		/* one listing of the folder says which of the variants exist: a missing one costs no failed open */
		char pdir[8192]; folder_of(prefix, pdir, sizeof pdir);
		const StrList *names = dir_pmr_names_exact(pdir);
		load_variant(names, prefix, ".pmr", import_path, unit, name);
		if (is_unix(files_os)) load_variant(names, prefix, "_unix.pmr", import_path, unit, name);
		const char *os = os_file(prefix);
		char suffix[64];
		snprintf(suffix, sizeof suffix, "_%s.pmr", os);
		load_variant(names, prefix, suffix, import_path, unit, name);
		/* a test build: the _test files join the module, after its other files. The module under test may be
		   only a _test file: black-box tests that import what they test, which nothing can import */
		if (module_tests == MODULE_TESTS_RUN || (module_tests != MODULE_TESTS_SKIP && mods.n > unit)) {
			const char *tos = os;
			for (int i = 0; i < 3; i++) {
				if (i == 1 && !is_unix(files_os)) continue;
				snprintf(suffix, sizeof suffix, i == 0 ? "_test.pmr" : i == 1 ? "_unix_test.pmr" : "_%s_test.pmr", tos);
				int f = load_variant(names, prefix, suffix, import_path, unit, name);
				if (f >= 0) { mods.v[f].is_test = 1; mods.v[f].tests_run = module_tests == MODULE_TESTS_RUN; }
			}
		}
	}
	if (mods.n == unit) {
		/* only on the way to the error: does the module have files for other OSes */
		static const char *oses[] = {"linux", "android", "macos", "windows", "wasm", "unix"};
		int other = 0;
		for (int i = 0; i < 6 && !exact; i++) { snprintf(path, sizeof path, "%s_%s.pmr", prefix, oses[i]); other |= access(path, R_OK) == 0; }
		const char *b = strrchr(prefix ? prefix : exact, '/'); b = b ? b + 1 : prefix ? prefix : exact;
		char msg[8192];
		snprintf(path, sizeof path, "%s_test.pmr", prefix ? prefix : "");
		if (!exact && tok != NONE && is_file(path)) snprintf(msg, sizeof msg, "%s only has a _test.pmr file and cannot be imported", str_of(import_path));
		else if (other) snprintf(msg, sizeof msg, "module %s has no file for %s: no %s.pmr%s%s%s or %s_%s.pmr", import_path != NONE ? str_of(import_path) : prefix,
			files_os, b, is_unix(files_os) ? ", " : "", is_unix(files_os) ? b : "", is_unix(files_os) ? "_unix.pmr" : "", b, files_os);
		else {
			struct stat st;
			int is_dir = !exact && stat(prefix, &st) == 0 && S_ISDIR(st.st_mode);
			snprintf(msg, sizeof msg, "cannot read %s%s%s%s%s%s", tok != NONE ? "module " : "", exact ? exact : prefix, exact ? "" : ".pmr",
				is_dir ? ": the folder " : "", is_dir ? prefix : "", is_dir ? " has no file named like itself, which would make it a module" : "");
		}
		if (tok != NONE) error_at(tok, "%s", msg); else load_fail("%s", msg);
		if (!load_lenient) { for (u32 i = 0; i < diags.n; i++) diag_print(&diags.v[i]); exit(1); }
		/* the library goes on with an empty module, so the rest of the program still checks */
		snprintf(path, sizeof path, "%s%s", exact ? exact : prefix, exact ? "" : ".pmr");
		add_file(path, xcalloc(1), 0, import_path, unit, name);
	}
	mods.v[unit].key = xstrdup(key);
	mods.v[unit].real_key = xstrdup(real_key);
	mods.v[unit].real_key_next = first;
	u32map_put(&real_keys, hash, unit);
	return unit;
}

/* the main file's module: x_linux.pmr builds module x; x_test.pmr is x's in pomar test */
int load_root(const char *file) {
	const char *b = strrchr(file, '/'); b = b ? b + 1 : file;
	size_t bl;
	if (is_pmr_name(file)) {
		size_t nl = strlen(b) - 4;
		int is_tf = is_test_stem(b, nl);
		if (is_tf && !test_build && !load_tests) { load_fail("%s is a test file: pomar test builds and runs it", file); return 1; }
		if (is_tf) nl -= 5;
		const char *os = os_suffix(b, nl, &bl);
		if (os && !os_matches(os)) { load_fail("%s is a file for %s, and this build is for %s", file, os, files_os); return 1; }
		char prefix[8192]; snprintf(prefix, sizeof prefix, "%.*s", (int)(b - file + (os ? bl : nl)), file);
		module_tests = test_build || load_tests ? MODULE_TESTS_RUN : MODULE_TESTS_SKIP;
		load_module(prefix, NULL, NONE, NONE);
	} else load_module(NULL, file, NONE, NONE);
	return 0;
}

/* the prelude: std/str.pmr, array.pmr, map.pmr and string.pmr declare Str, Array, Map and String and
   their functions, std/core.pmr the free ones; all are in every program */
static void load_prelude(void) {
	static const struct { const char *file, *name; u32 *mod; } prelude[] = {
		{"str", "std_str", &prelude_mod}, {"array", "std_array", &prelude_array_mod}, {"map", "std_map", &prelude_map_mod},
		{"string", "std_string", &prelude_string_mod}, {"core", "std_core", &prelude_core_mod},
		{"mem", "std_mem", &prelude_mem_mod}, {"op", "std_op", &prelude_op_mod},
	};
	for (size_t i = 0; i < sizeof prelude / sizeof prelude[0]; i++) {
		char path[8192]; snprintf(path, sizeof path, "%s/%s", std_dir, prelude[i].file);
		*prelude[i].mod = load_module(path, NULL, NONE, NONE);
		/* not named str, array, map: the symbols of a user's own module of that name must not collide */
		mods.v[*prelude[i].mod].name = intern(prelude[i].name, (u32)strlen(prelude[i].name));
	}
}

/* follow imports breadth first; modules[0] is the main module. In a test build the project's imported modules read
   their _test files too, so a test reaches the helpers an imported module's tests declare whether it runs alone or
   with the whole project; std and vendor never do, and no imported module's tests run (Module.tests_run). */
U32Map import_targets;
static void load_imports(const char *root_dir) {
	int imported_tests = test_build || load_tests ? MODULE_TESTS_HELPERS : MODULE_TESTS_SKIP;
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			if (NK(n) != N_IMPORT) continue;
			const char *ip = str_of(NA(n));
			const char *last = strrchr(ip, '/'); last = last ? last + 1 : ip;
			size_t bl; const char *os = os_suffix(last, strlen(last), &bl);
			if (os) {
				error_at(NT(n), "%s is the %s file of module %.*s, import \"%.*s\"", last, os, (int)(last - ip + bl), ip, (int)(last - ip + bl), ip);
				u32map_put(&import_targets, n, mods.v[mi].unit);   /* any module: checking stops before it matters */
				continue;
			}
			if (ends_with(last, "_test")) {
				int ml = (int)(last - ip + strlen(last) - 5);
				error_at(NT(n), "%s is the test file of module %.*s, import \"%.*s\"", last, ml, ip, ml, ip);
				u32map_put(&import_targets, n, mods.v[mi].unit);   /* any module: checking stops before it matters */
				continue;
			}
			char path[8192];
			int lib = !strncmp(ip, "std/", 4) || !strncmp(ip, "vendor/", 7);
			module_tests = lib ? MODULE_TESTS_SKIP : imported_tests;
			if (!strncmp(ip, "std/", 4)) snprintf(path, sizeof path, "%s/%s", std_dir, ip + 4);
			else if (!strncmp(ip, "vendor/", 7)) snprintf(path, sizeof path, "%s/%s", vendor_dir, ip + 7);
			else if (!strncmp(ip, "./", 2) || !strncmp(ip, "../", 3)) {
				/* relative to the importing file's folder */
				const char *importer = mods.v[mi].path, *slash = strrchr(importer, '/');
				snprintf(path, sizeof path, "%.*s/%s", slash ? (int)(slash - importer) : 1, slash ? importer : ".", ip);
				norm_path(path);
			}
			else snprintf(path, sizeof path, "%s/%s", root_dir, ip);
			{	/* a file of the importer's own folder module needs no import */
				char here[8192], there[8192];
				folder_of(mods.v[mi].path, here, sizeof here); folder_of(path, there, sizeof there);
				norm_path(here); norm_path(there);
				int sibling = !strcmp(here, there) && is_folder_module(here) && !is_folder_module(path) && strcmp(last_seg(path), last_seg(here));
				if (sibling) {
					error_at(NT(n), "%s is a file of this module: its names are in scope without an import", last);
					u32map_put(&import_targets, n, mods.v[mi].unit);   /* any module: checking stops before it matters */
					continue;
				}
			}
			u32map_put(&import_targets, n, load_module(path, NULL, NA(n), NT(n)));
		}
	}
	module_tests = MODULE_TESTS_SKIP;
}

/* Skip tests in the prelude. load_imports decides which dependencies supply test helpers. */
void load_program(const char *root_dir) {
	module_tests = MODULE_TESTS_SKIP;
	load_prelude();
	load_imports(root_dir);
}

/* imports must not form a cycle */
static int visit(u32 m, u8 *state, VecU32 *order) {
	if (state[m] == 2) return 1;
	if (state[m] == 1) {
		if (diag_collect) error_at(NONE, "import cycle through %s", mods.v[m].path);
		else { phase_break(); fprintf(stderr, "error: import cycle through %s\n", mods.v[m].path); n_errors++; n_errors_shown++; }
		return 0;
	}
	state[m] = 1;
	for (u32 f = m; f < mods.n && mods.v[f].unit == m; f++) {   /* the module's files, in order */
		u32 root = mods.v[f].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 n = extra.v[NA(root) + i];
			/* an import that named a module's OS or test file points back at its own module, after its error */
			if (NK(n) != N_IMPORT) continue;
			u32 target = u32map_get(&import_targets, n);
			if (target != m && !visit(target, state, order)) return 0;
		}
	}
	state[m] = 2;
	vpush(*order, m);
	return 1;
}
int load_order(void) {
	u8 *state = xcalloc(mods.n);
	int ok = 1;
	/* the prelude first: any module may call into it from a global initializer without importing it */
	u32 prelude[] = {prelude_mod, prelude_array_mod, prelude_map_mod, prelude_string_mod, prelude_core_mod, prelude_mem_mod, prelude_op_mod};
	for (size_t i = 0; i < sizeof prelude / sizeof prelude[0] && ok; i++)
		if (prelude[i] != NONE) ok = visit(mods.v[prelude[i]].unit, state, &module_init_order);
	for (u32 m = 0; m < mods.n && ok; m++) if (mods.v[m].unit == m) ok = visit(m, state, &module_init_order);
	free(state);
	return !ok;
}

void load_reset(void) {
	folder_answers.n = 0;   /* the files may have changed since */
	for (u32 i = 0; i < dir_infos.n; i++) {
		DirInfo *di = dir_infos.v[i];
		if (!di) continue;
		for (u32 k = 0; k < di->pmrs.n; k++) free(di->pmrs.v[k]);
		free(di->pmrs.v); free(di->real); free(di);
	}
	dir_infos.n = 0;
	for (u32 i = 0; i < mods.n; i++) { free(mods.v[i].path); free(mods.v[i].src); free(mods.v[i].line_start); free(mods.v[i].key); free(mods.v[i].real_key); }
	mods.n = 0;
	for (u32 e = 0; e < embeds.n; e++) { free(embeds.v[e].path); free(embeds.v[e].bytes); }
	embeds.n = 0;
	module_init_order.n = 0;
	u32map_clear(&real_keys);
	u32map_clear(&import_targets);
	module_tests = MODULE_TESTS_SKIP;
}

/* ---- #build ---- */
int build_value(const char *key, const char **str) {
	static const char *oses[] = {"linux", "android", "macos", "windows", "wasm"};
	const char *os = build_wasm ? "wasm" : files_os;
	if (!strcmp(key, "debug")) return !build_release;
	if (!strcmp(key, "release")) return build_release;
	if (!strcmp(key, "test")) return test_build;
	if (!strcmp(key, "memtrace")) return build_memtrace;
	for (int i = 0; i < 5; i++) if (!strcmp(key, oses[i])) return !strcmp(os, key) || (i == 0 && !strcmp(os, "android"));
	if (!strcmp(key, "unix")) return is_unix(os);
	if (!strcmp(key, "x64")) return !build_wasm && !strcmp(build_arch, "x64");
	if (!strcmp(key, "arm64")) return !build_wasm && !strcmp(build_arch, "arm64");
	if (!strcmp(key, "os")) { *str = os; return 2; }
	if (!strcmp(key, "arch")) { *str = build_wasm ? "wasm32" : build_arch; return 2; }
	return -1;
}
