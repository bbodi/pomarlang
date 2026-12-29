/* The driver: load the modules a program imports, check them, generate code, link.
 *
 * main, at the end, reads the command line and runs the stages of a build; what they need comes first,
 * in this order (each a ---- heading below):
 *
 *   paths, files and small helpers
 *   the toolchain and the targets          the C compiler and linker, --target
 *   the program's libraries and its main   #library, finding fn main, --target wasm's FFI rules
 *   #c_source                              where a module's C files are cached, and what they include
 *   child processes                        a shell command, or a program with its arguments
 *   the direct link                        Linux debug builds start ld.mold with what cc would hand it
 *   file name patterns
 *   #c_source, the build itself
 *   --target web                           the page around the program, the program's JS libraries
 *   pomar test                             one process per test, the report
 *   phase timings
 *   the front end                          load, order, check
 *   pomar check --fix
 *   pomar check --watch
 *   the command line                       pomar doctor, usage, the options
 *   the stages of a build                  what main runs, in its order
 *   main */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* sched_getaffinity */
#endif
#include "load.h"
#include "gen.h"
#include "fmt.h"
#include "apicmd.h"
#include "auditcmd.h"
#include "tinygen.h"
#include "os.h"
#ifndef _MSC_VER
#include <sys/time.h>
#include <unistd.h>
#endif
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <ctype.h>
#ifdef __GLIBC__
#include <malloc.h>   /* malloc_trim */
#endif
#ifdef _WIN32
/* children are CreateProcess handles: no fork, signals or glob */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define NOGDI
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#define mkdir(path, mode) _mkdir(path)
#define getpid _getpid
#define isatty _isatty
#undef PATH_MAX
#define PATH_MAX 4096   /* MinGW says 260, the old MAX_PATH; paths are longer, and the buffers here are sized as on Linux */
typedef HANDLE Proc;
#define NO_PROC NULL
#else
#include <sys/wait.h>
#include <glob.h>
#include <spawn.h>
extern char **environ;
typedef pid_t Proc;
#define NO_PROC ((pid_t)-1)
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

/* ---- paths, files and small helpers ---- */

static char exe_dir[4096];
/* snprintf into a fixed buffer, false when it did not fit: a cut path or command points somewhere else */
static inline int fits_n(int n, size_t cap) { return n >= 0 && (size_t)n < cap; }
#define FITS(buf, cap, ...) fits_n(snprintf(buf, cap, __VA_ARGS__), (cap))
static int too_long(const char *s) { fprintf(stderr, "pomar: path too long: %.200s...\n", s); return 1; }

#ifdef _WIN32
static void slashes(char *p) { for (; *p; p++) if (*p == '\\') *p = '/'; }
#endif

/* text that grows: a command and the lists in it are never cut to a buffer */
typedef struct { char *s; size_t n, cap; } Text;
static void text_addv(Text *t, const char *f, va_list ap) {
	va_list again; va_copy(again, ap);
	int n = vsnprintf(NULL, 0, f, again);
	va_end(again);
	if (n < 0) { fprintf(stderr, "pomar: cannot format %s\n", f); exit(1); }
	if (t->n + (size_t)n + 1 > t->cap) { t->cap = (t->n + (size_t)n + 1) * 2; t->s = xrealloc(t->s, t->cap); }
	vsnprintf(t->s + t->n, (size_t)n + 1, f, ap);
	t->n += (size_t)n;
}
static void text_add(Text *t, const char *f, ...) { va_list ap; va_start(ap, f); text_addv(t, f, ap); va_end(ap); }
static void text_add_bytes(Text *t, const char *s, size_t n) {
	if (t->n + n + 1 > t->cap) { t->cap = (t->n + n + 1) * 2; t->s = xrealloc(t->s, t->cap); }
	memcpy(t->s + t->n, s, n);
	t->n += n;
	t->s[t->n] = 0;
}
static const char *text_str(const Text *t) { return t->s ? t->s : ""; }

#ifdef _WIN32
/* One argument for the Windows C runtime. The caller leaves room for 2 * strlen(s) + 3 bytes. */
static char *win_arg(char *out, const char *s) {
	if (*s && !strpbrk(s, " \t\"")) {
		size_t n = strlen(s); memcpy(out, s, n); return out + n;
	}
	*out++ = '"';
	for (size_t bs = 0;; s++) {
		if (*s == '\\') { bs++; continue; }
		size_t rep = *s == '"' || !*s ? bs * 2 : bs;
		while (rep--) *out++ = '\\';
		bs = 0;
		if (!*s) break;
		if (*s == '"') *out++ = '\\';
		*out++ = *s;
	}
	*out++ = '"';
	return out;
}
#endif

/* A generated tool argument. Windows launches the program directly; on Unix sh parses the command.
   Plain words keep their spelling so the hashed flags of a cached C object remain the same. */
static char *quoted(const char *f, ...) {
	Text raw = {0};
	va_list ap; va_start(ap, f); text_addv(&raw, f, ap); va_end(ap);
	const char *s = raw.s;
#ifdef _WIN32
	if (*s && !strpbrk(s, " \t\"")) return raw.s;
	char *q = xrealloc(NULL, 2 * raw.n + 3);
	*win_arg(q, s) = 0;
	free(raw.s);
	return q;
#else
	if (*s && !s[strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_@%+=:,./-")]) return raw.s;
	Text q = {0};
	text_add(&q, "'");
	for (; *s; s++) text_add(&q, *s == '\'' ? "'\\'%c" : "%c", *s);
	text_add(&q, "'");
	free(raw.s);
	return q.s;
#endif
}
static int run_command(const char *cmd);

/* where pomar run and pomar test keep their programs and output */
static const char *tmp_dir(void) {
#ifdef _WIN32
	static char dir[PATH_MAX];
	if (!dir[0]) {
		DWORD n = GetTempPathA(sizeof dir, dir);
		if (n == 0 || n >= sizeof dir) strcpy(dir, ".");
		slashes(dir);
		size_t l = strlen(dir);
		while (l > 1 && dir[l - 1] == '/') dir[--l] = 0;
	}
	return dir;
#else
	static char dir[PATH_MAX];
	if (!dir[0]) {
		const char *env = getenv("TMPDIR");
		if (!env || !env[0]) {
			snprintf(dir, sizeof dir, "/tmp");
		} else {
			if (!FITS(dir, sizeof dir, "%s", env)) {
				fprintf(stderr, "pomar: TMPDIR path too long: %.200s...\n", env);
				exit(1);
			}
			size_t l = strlen(dir);
			while (l > 1 && dir[l - 1] == '/') dir[--l] = 0;
			struct stat sb;
			if (stat(dir, &sb) != 0) {
				fprintf(stderr, "pomar: TMPDIR '%s' is not a writable directory: %s\n", dir, strerror(errno));
				exit(1);
			}
			if (!S_ISDIR(sb.st_mode)) {
				fprintf(stderr, "pomar: TMPDIR '%s' is not a writable directory: not a directory\n", dir);
				exit(1);
			}
			if (access(dir, W_OK | X_OK) != 0) {
				fprintf(stderr, "pomar: TMPDIR '%s' is not a writable directory: %s\n", dir, strerror(errno));
				exit(1);
			}
		}
	}
	return dir;
#endif
}

/* the absolute path, '/' separated; NULL when there is no such file */
static char *real_path(const char *path, char *out) {
#ifdef _WIN32
	struct stat sb;
	if (stat(path, &sb) || !_fullpath(out, path, PATH_MAX)) return NULL;
	slashes(out);
	return out;
#else
	return realpath(path, out);
#endif
}

/* a finished object moved to its name; another build may have put the same object there first */
static int move_file(const char *from, const char *to) {
	if (rename(from, to) == 0) return 0;
	struct stat sb;
	if (stat(to, &sb) == 0) { remove(from); return 0; }
	return -1;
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
	if (fread(in, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(in); return; }
	fclose(f);
	char tmp[PATH_MAX + 32];
	if (!FITS(tmp, sizeof tmp, "%s.tmp", path)) { free(in); return; }
	FILE *o = fopen(tmp, "wb");
	if (!o) { free(in); return; }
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
	if (fclose(o) != 0 || pmr_replace_file(tmp, path) != 0) remove(tmp);
	free(in);
}

/* ---- the toolchain and the targets ---- */

/* the OS the program is built for: picks #library names and only = platforms */
static const char *target_os;
/* Native library outputs share PIC code generation and the library runtime. */
static int build_shared, build_archive;

/* --target wasm: prog.wasm's #js_source libraries are listed in prog.libs.mjs, where host.mjs looks */
static void wasm_libs_path(const char *exe, char *out, size_t cap) {
	size_t n = strlen(exe);
	if (ends_with(exe, ".wasm")) n -= 5;
	snprintf(out, cap, "%.*s.libs.mjs", (int)n, exe);
}

/* a built program, and the .dSYM dsymutil wrote beside it, or the .libs.mjs of a wasm one */
static void remove_exe(const char *exe, int dsym) {
	remove(exe);
	if (ends_with(exe, ".wasm")) { char libs[PATH_MAX + 16]; wasm_libs_path(exe, libs, sizeof libs); remove(libs); }
	if (!dsym) return;
	(void)run_command(xfmt("rm -rf %s", quoted("%s.dSYM", exe)));
}

#ifndef _WIN32
/* mold's flags for cc: the direct link learns what cc makes of exactly these */
#define MOLD_THREADS_4 "--thread-count=4"
static const char mold_flags[] = " -fuse-ld=mold -Wl," MOLD_THREADS_4;
#endif

/* The C compiler and linker, and how it spells things. brew: Homebrew's prefix, for a native macOS build */
typedef struct { char cc[PATH_MAX + 64]; int msvc; char ld[64]; const char *brew; char link[PATH_MAX + 64]; } Toolchain;
static int find_on_path(const char *name, char *out, size_t cap);

/* Apple's clang searches /usr/local, Intel Homebrew's prefix, but not /opt/homebrew, Apple silicon's:
   #library("SDL2") and <raylib.h> are found there as on Linux in /usr. 0 when there is none */
static const char *homebrew_prefix(void) {
	const char *p = getenv("HOMEBREW_PREFIX");
	if (!p || !*p) p = "/opt/homebrew";
	struct stat sb;
	return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode) ? p : NULL;
}

static Toolchain toolchain(const char *name) {
	Toolchain t; memset(&t, 0, sizeof t);
#ifdef _WIN32
	const char *dflt = "cl";
#else
	const char *dflt = "cc";
#endif
	if (!name || !*name) name = dflt;
	const char *base = strrchr(name, '/'); base = base ? base + 1 : name;
#ifdef _WIN32
	const char *back = strrchr(base, '\\'); if (back) base = back + 1;
#endif
	t.msvc = !strcmp(base, "cl") || !strcmp(base, "cl.exe");
	/* CC also accepts command prefixes such as "zig cc". An existing compiler path is one argument. */
	struct stat st;
	const char *command = stat(name, &st) == 0 && !S_ISDIR(st.st_mode) ? quoted("%s", name) : name;
	if (!FITS(t.cc, sizeof t.cc, "%s", command)) { fprintf(stderr, "pomar: the C compiler's command is too long: %.200s...\n", name); exit(1); }
	snprintf(t.link, sizeof t.link, "link");
#ifdef _WIN32
	/* MSVC's link.exe, the one beside cl.exe: Git's usr/bin, first on PATH in its bash, has coreutils' link.exe */
	char cl[PATH_MAX];
	if (t.msvc && (strpbrk(name, "/\\") ? snprintf(cl, sizeof cl, "%s", name) > 0 : find_on_path("cl", cl, sizeof cl))) {
		char *slash = strrchr(cl, '/'), *back = strrchr(cl, '\\');
		if (back > slash) slash = back;
		if (slash) {
			char link[PATH_MAX];
			snprintf(link, sizeof link, "%.*s%clink.exe", (int)(slash - cl), cl, *slash);   /* cl's own separator */
			if (access(link, 0) == 0) snprintf(t.link, sizeof t.link, "%s", quoted("%s", link));
		}
	}
#endif
#ifndef _WIN32
	/* the fastest linker on PATH; mold, then lld, else the compiler's default.
	   Both link ELF only, so a macOS program keeps the system ld64.
	   mold's cc flags ask for four threads: one per core costs more to start than these links take.
	   Only a direct link of large debug objects on eight or more CPUs swaps in eight, when it launches */
	/* zig cc links with its own lld and rejects mold's flags */
	size_t first = strcspn(name, " \t");
	int zig = first >= 3 && !strncmp(name + first - 3, "zig", 3) && (first == 3 || name[first - 4] == '/');
	if (!t.msvc && !zig && strcmp(target_os, "macos") && !getenv("POMAR_NO_FAST_LD")) {
		const char *path = getenv("PATH");
		const char *cands[2] = {"mold", "ld.lld"};
		const char *flags[2] = {mold_flags, " -fuse-ld=lld"};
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
#endif
	return t;
}

/* the full path of name on PATH, or 0 */
static int find_on_path(const char *name, char *out, size_t cap) {
#ifdef _WIN32
	const char sep = ';'; const char *ext = ".exe"; const char *dir_sep = "\\";   /* as PATH spells its folders */
#else
	const char sep = ':'; const char *ext = ""; const char *dir_sep = "/";
#endif
	if (strchr(name, '/')) { snprintf(out, cap, "%s", name); return access(out, 0) == 0; }
	for (const char *p = getenv("PATH"); p && *p; ) {
		const char *e = strchr(p, sep); size_t n = e ? (size_t)(e - p) : strlen(p);
		size_t dir_n = n;
		while (dir_n > 1 && (p[dir_n - 1] == '/' || p[dir_n - 1] == '\\')) dir_n--;   /* C:\nodejs\ has its own */
		snprintf(out, cap, "%.*s%s%s%s", (int)dir_n, p, dir_sep, name, ext);
		if (n && access(out, 0) == 0) return 1;
		p = e ? e + 1 : p + n;
	}
	return 0;
}

/* --target wasm: the C compiler and linker for wasm32, as command prefixes. clang and wasm-ld, else zig,
   which carries both (zig wasm-ld). Apple's clang ships no wasm-ld: Homebrew's lld or llvm has one.
   POMAR_WASM_LD names one. 0, and unless quiet a message, when there is neither. */
static const char *wasm_cc, *wasm_ld;
static int find_wasm_tools(int quiet) {
	if (wasm_cc) return 1;
	char p[PATH_MAX], ld[PATH_MAX] = "";
	int zig = find_on_path("zig", p, sizeof p);
	const char *env = getenv("POMAR_WASM_LD");
	if (env && *env) snprintf(ld, sizeof ld, "%s", env);
	else if (find_on_path("wasm-ld", p, sizeof p)) snprintf(ld, sizeof ld, "%s", p);
#ifndef _WIN32
	const char *cellars[] = {"/opt/homebrew/opt", "/usr/local/opt"};
	for (int i = 0; i < 2 && !ld[0]; i++) {
		DIR *d = opendir(cellars[i]); if (!d) continue;
		char best[PATH_MAX] = "";
		for (struct dirent *de; (de = readdir(d)); ) {
			if (strncmp(de->d_name, "lld", 3) && strncmp(de->d_name, "llvm", 4)) continue;
			char c[PATH_MAX]; snprintf(c, sizeof c, "%s/%s/bin/wasm-ld", cellars[i], de->d_name);
			if (access(c, X_OK) == 0 && (!best[0] || strcmp(c, best) > 0)) snprintf(best, sizeof best, "%s", c);   /* the newest version */
		}
		closedir(d);
		if (best[0]) snprintf(ld, sizeof ld, "%s", best);
	}
#endif
	if (ld[0]) wasm_ld = quoted("%s", ld);
	else if (zig) wasm_ld = "zig wasm-ld";
	/* zig cc puts DWARF in by default, which would grow the .wasm fourfold */
	if (find_on_path("clang", p, sizeof p)) wasm_cc = "clang --target=wasm32";
	else if (zig) wasm_cc = "zig cc -target wasm32-freestanding -fno-sanitize=undefined -g0";
	if (wasm_cc && wasm_ld) return 1;
	if (!quiet) fprintf(stderr, "pomar: --target wasm found no %s on PATH. It needs clang and wasm-ld (sudo apt install clang lld; macOS: brew install lld), or zig (https://ziglang.org/download/; Windows: winget install zig.zig)\n",
		wasm_cc ? "wasm-ld" : "clang");
	wasm_cc = NULL;
	return 0;
}

/* --target: what tinygen writes objects for. Not the host, so zig cc compiles the C and links, or for
   Android the NDK's clang (zig has no C library for it): zig is then that clang's name, which says the
   lowest Android version the program runs on. */
typedef struct { const char *name, *os, *zig; tyg_arch arch; tyg_os tos; } Target;
static const Target targets[] = {
	{"linux-x64",   "linux",   "x86_64-linux-gnu",   TYG_ARCH_X64,   TYG_OS_LINUX},
	{"linux-arm64", "linux",   "aarch64-linux-gnu",  TYG_ARCH_ARM64, TYG_OS_LINUX},
	{"macos-x64",   "macos",   "x86_64-macos",       TYG_ARCH_X64,   TYG_OS_DARWIN},
	{"macos-arm64", "macos",   "aarch64-macos",      TYG_ARCH_ARM64, TYG_OS_DARWIN},
	{"windows-x64", "windows", "x86_64-windows-gnu", TYG_ARCH_X64,   TYG_OS_WINDOWS},
	{"android-arm64", "android", "aarch64-linux-android29", TYG_ARCH_ARM64, TYG_OS_LINUX},
	{"android-x64",   "android", "x86_64-linux-android29",  TYG_ARCH_X64,   TYG_OS_LINUX},
};
static int is_android(const Target *t) { return t && !strcmp(t->os, "android"); }

/* only = os in #library and #c_source: the target's OS, or linux on Android */
static int only_matches(const char *only) {
	return !only || !strcmp(only, target_os) || (!strcmp(only, "linux") && !strcmp(target_os, "android"));
}

/* The Android SDK: $ANDROID_HOME, $ANDROID_SDK_ROOT, else where Android Studio puts it. 0 when none */
static int android_sdk(char *out, size_t cap) {
	const char *env = getenv("ANDROID_HOME"); if (!env || !*env) env = getenv("ANDROID_SDK_ROOT");
	if (env && *env) snprintf(out, cap, "%s", env);
	else {
		const char *home = getenv("HOME"); if (!home) return 0;
#ifdef __APPLE__
		snprintf(out, cap, "%s/Library/Android/sdk", home);
#else
		snprintf(out, cap, "%s/Android/Sdk", home);
#endif
	}
	struct stat sb;
	return stat(out, &sb) == 0 && S_ISDIR(sb.st_mode);
}

/* versions like 30.0.16248370, compared number by number: <0, 0 or >0 */
static int version_cmp(const char *a, const char *b) {
	while (*a || *b) {
		char *ea, *eb;
		long x = strtol(a, &ea, 10), y = strtol(b, &eb, 10);
		if (x != y) return x < y ? -1 : 1;
		if (ea == a && eb == b) break;   /* not a number: equal so far */
		a = *ea ? ea + 1 : ea; b = *eb ? eb + 1 : eb;
	}
	return 0;
}

/* The NDK's clang for an Android target: in $ANDROID_NDK_HOME, else the SDK's newest NDK. 1 when found */
static int android_clang(const Target *t, char *out, size_t cap) {
	char ndk[PATH_MAX + 300] = "", sdk[PATH_MAX];
	const char *env = getenv("ANDROID_NDK_HOME"); if (!env || !*env) env = getenv("ANDROID_NDK_ROOT");
	if (env && *env) snprintf(ndk, sizeof ndk, "%s", env);
	else if (android_sdk(sdk, sizeof sdk)) {
		char dir[PATH_MAX + 8]; snprintf(dir, sizeof dir, "%s/ndk", sdk);
		DIR *d = opendir(dir);
		char best[256] = "";
		for (struct dirent *de; d && (de = readdir(d)); ) {
			if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
			if (!best[0] || version_cmp(de->d_name, best) > 0) snprintf(best, sizeof best, "%s", de->d_name);
		}
		if (d) closedir(d);
		if (best[0]) snprintf(ndk, sizeof ndk, "%s/%s", dir, best);
	}
	if (!ndk[0]) return 0;
#ifdef __APPLE__
	const char *host = "darwin-x86_64";   /* the NDK's one macOS build, universal */
#else
	const char *host = "linux-x86_64";
#endif
	snprintf(out, cap, "%s/toolchains/llvm/prebuilt/%s/bin/%s-clang", ndk, host, t->zig);
	return access(out, X_OK) == 0;
}

/* ---- the program's libraries and its main ---- */

/* whether the #library record rec has the key */
static int has_key(u32 rec, const char *key) {
	for (u32 k = 0; k < extra.v[rec]; k++) if (!strcmp(str_of(extra.v[rec + 1 + 2 * k]), key)) return 1;
	return 0;
}

/* #library and #framework in every module, turned into linker arguments for this platform */
static int collect_libraries(Toolchain *tc, int wasm, Text *libs) {
	if (tc->brew && !wasm) text_add(libs, " %s", quoted("-L%s/lib", tc->brew));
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
				/* Android takes the linux name unless an android one is given, before or after it */
				else if (!strcmp(key, "linux") && !strcmp(target_os, "android") && !has_key(rec, "android")) name = val;
			}
			if (!only_matches(only)) continue;
			if (NX(d) == LIB_C_SOURCE) continue;  /* #c_source: compiled by build_c_sources */
			if (NX(d) == LIB_JS_SOURCE) continue;  /* #js_source: the wasm host's, see js_sources */
			if (wasm) continue;  /* the wasm host provides foreign calls */
			if (NX(d)) {  /* #framework */
				if (strcmp(target_os, "macos")) continue;
				text_add(libs, " -framework %s", quoted("%s", name));
			} else if (tc->msvc) {
				text_add(libs, " %s", quoted("%s%s", name, ends_with(name, ".lib") ? "" : ".lib"));
			} else if (strchr(name, '/') || ends_with(name, ".a") || ends_with(name, ".so") || ends_with(name, ".dylib")) {
				text_add(libs, " %s", quoted("%s", name));  /* a path to the library file */
			} else {
				int bare = (int)strlen(name) - (ends_with(name, ".lib") ? 4 : 0);
				text_add(libs, " %s", quoted("-l%.*s", bare, name));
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
		for (;;) {
			if (!strncmp(p, "pub ", 4)) { p += 4; continue; }
			if (!strncmp(p, "#alloc ", 7)) { p += 7; continue; }
			if (!strncmp(p, "#unsafe ", 8)) { p += 8; continue; }
			break;
		}
		if (!strncmp(p, "fn main(", 8) || !strncmp(p, "fn main (", 9)) found = 1;
		line = strchr(line, '\n');
		if (line) line++;
	}
	free(s);
	return found;
}

/* pomar build dir: the project is the directory; its one file with fn main is the program.
   pomar check dir (any) takes main.pmr or the first by name, and NULL when there is none: it checks them all. */
static char *find_main(const char *dir, int any) {
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/main.pmr", dir);
	if (declares_main(path)) return xstrdup(path);
	DIR *d = opendir(dir);
	if (!d) { fprintf(stderr, "pomar: cannot open directory %s\n", dir); exit(1); }
	char *found[64]; int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (!is_pmr_name(e->d_name)) continue;
		if (is_test_name(e->d_name)) continue;   /* a test file is never the program */
		size_t bl; const char *os = os_suffix(e->d_name, l - 4, &bl);
		if (os && !os_matches(os)) continue;   /* another OS's file */
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		if (declares_main(path) && n < 64) found[n++] = xstrdup(path);
	}
	closedir(d);
	if (n > 1 && any) qsort(found, (size_t)n, sizeof found[0], cmp_str);
	if (n == 1 || (n && any)) return found[0];
	if (n == 0 && any) return NULL;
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
			if (NK(d) != N_LIBRARY || NX(d) != LIB_C_SOURCE) continue;
			const char *only = NULL;
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) if (!strcmp(str_of(extra.v[rec + 1 + 2 * k]), "only")) only = str_of(extra.v[rec + 2 + 2 * k]);
			if (only_matches(only)) return 1;
		}
	}
	return 0;
}

/* --target wasm: a struct crosses by value only to C that clang builds for wasm32 too. Its
   pointer fields are 8 bytes here and 4 in that C, so a struct holding one cannot cross. An extern
   in a module without #c_source is a host import, which would get a pointer to the struct (the
   wasm32 C ABI), not its fields. */
/* a struct holding a pointer, by value in a function pointer's signature or in one it takes or gives,
   or NONE. Function pointer types nest without cycles: a struct ends the walk */
static TypeId wasm_fn_ptr_struct(TypeId fn) {
	Type *ty = &types.v[fn];
	for (u32 i = 0; i <= ty->count; i++) {
		TypeId t = i < ty->count ? tfields.v[types.v[fn].fields + i].type : types.v[fn].b;
		if (TK(t) == TY_PTR) {   /* only a pointer to a function pointer leads on: a *HasPtr is an address */
			TypeId pointee = type_opt_niche(types.v[t].a) ? types.v[types.v[t].a].a : types.v[t].a;
			if (TK(pointee) != TY_FNPTR) continue;
			t = pointee;
		}
		if (type_opt_niche(t)) t = types.v[t].a;
		if (TK(t) == TY_STRUCT && ffi_holds_ptr(t)) return t;
		if (TK(t) == TY_FNPTR) { TypeId bad = wasm_fn_ptr_struct(t); if (bad != NONE) return bad; }
	}
	return NONE;
}

static void check_wasm_ffi(void) {
	for (u32 d = 0; d < decls.n; d++) {
		int is_ext = decls.v[d].kind == D_EXTERN;
		int is_exp = decls.v[d].kind == D_FN && !(decls.v[d].flags & (DF_GENERIC | DF_BUILTIN))
		          && sigs.v[decls.v[d].aux].is_export;
		if (!is_ext && !is_exp) continue;
		Sig *s = &sigs.v[decls.v[d].aux];
		for (u32 i = 0; i <= s->np; i++) {
			TypeId t = i < s->np ? sparams.v[s->pstart + i].type : s->ret;
			u32 tok = i < s->np ? sparams.v[s->pstart + i].tok : decls.v[d].tok;
			TypeId inner = type_opt_niche(t) ? types.v[t].a : t;
			int by_ptr = TK(inner) == TY_PTR;   /* *(*#unsafe fn): the host gets an address, not the index */
			if (by_ptr) inner = type_opt_niche(types.v[inner].a) ? types.v[types.v[inner].a].a : types.v[inner].a;
			if (TK(inner) == TY_FNPTR) {
				/* a wasm function pointer is an index into the module's table: the host has no use for it */
				TypeId held = wasm_fn_ptr_struct(inner);
				int own_c = module_has_c_source(decls.v[d].mod);
				if (held != NONE)
					error_at(tok, "%s takes or gives %s by value, which holds a pointer, so it can't cross to C under --target wasm (C's pointers are 4 bytes there)",
						type_str(t), type_str(held));
				else if (!by_ptr && is_ext && !own_c)
					error_at(tok, "%s can't cross to %s under --target wasm: no #c_source in this module, so it is a host import",
						type_str(t), str_of(decls.v[d].name));
				else if (!by_ptr && is_exp && !own_c)
					error_at(tok, "%s can't cross on #export %s under --target wasm: the host has no use for a table index",
						type_str(t), str_of(decls.v[d].name));
				continue;
			}
			if (TK(t) != TY_STRUCT) continue;
			if (ffi_holds_ptr(t))
				error_at(tok, "%s holds a pointer, so it can't cross to C by value under --target wasm (C's pointers are 4 bytes there)", type_str(t));
			else if (is_ext && !module_has_c_source(decls.v[d].mod))
				error_at(tok, "%s can't cross by value to %s under --target wasm: no #c_source in this module, so it is a host import",
					type_str(t), str_of(decls.v[d].name));
			else if (is_exp && !module_has_c_source(decls.v[d].mod))
				error_at(tok, "%s can't cross by value on #export %s under --target wasm", type_str(t), str_of(decls.v[d].name));
		}
	}
}

/* ---- #c_source: a module's own C files, compiled, cached and linked ---- */
static u64 fnv64(const void *p, size_t n, u64 h) {
	const u8 *b = p;
	for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
	return h;
}

static int mkdirs(const char *path);

/* ~/.cache/pomar/sub (%LOCALAPPDATA%/pomar/sub on Windows): c for compiled C objects, link for what cc passes its linker */
static void cache_dir(const char *sub, char *cache, size_t cap) {
#ifdef _WIN32
	const char *local = getenv("LOCALAPPDATA");
	if (!FITS(cache, cap, "%s/pomar/%s", local && *local ? local : tmp_dir(), sub)) {
		fprintf(stderr, "pomar: cache path too long\n");
		exit(1);
	}
	slashes(cache);
#else
	const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	int ok;
	if (xdg && *xdg) ok = FITS(cache, cap, "%s/pomar/%s", xdg, sub);
	else ok = FITS(cache, cap, "%s/.cache/pomar/%s", home && *home ? home : tmp_dir(), sub);
	if (!ok) { fprintf(stderr, "pomar: cache path too long\n"); exit(1); }
#endif
	mkdirs(cache);   /* a fresh machine may have no ~/.cache yet */
}

static void phase_begin(const char *name);
static void phase_end(const char *tail);

/* the runtime compiled by cc with flags, once, and cached: for --target, and for wasm32.
   The host's is build/rt.o. */
static int runtime_obj(const char *cc, int msvc, const char *flags, char *obj, size_t cap) {
	char src[PATH_MAX];
	if (!FITS(src, sizeof src, "%s/../rt/rt.c", exe_dir)) return too_long(exe_dir);
	u32 len; char *text = read_file(src, &len);
	if (!text) { fprintf(stderr, "pomar: cannot read %s\n", src); return 1; }
	u64 h = fnv64(text, len, 1469598103934665603ull);
	h = fnv64(cc, strlen(cc), h); h = fnv64(flags, strlen(flags), h);
	free(text);
	/* rt.c's own headers and wasm32's stand-in libc: a change to one of them is a change to the runtime */
	static const char *const headers[] = { "pow10.h", "g10.h", "memory.h", "memory_debug.h", "memory_containers.h", "memtrace.h",
		"wasm/include/math.h", "wasm/include/stdlib.h", "wasm/include/string.h" };
	for (size_t i = 0; i < sizeof headers / sizeof *headers; i++) {
		char hp[PATH_MAX];
		if (!FITS(hp, sizeof hp, "%s/../rt/%s", exe_dir, headers[i])) return too_long(exe_dir);
		u32 hl; char *ht = read_file(hp, &hl);
		if (ht) { h = fnv64(ht, hl, h); free(ht); }
	}
	char cache[PATH_MAX]; cache_dir("c", cache, sizeof cache);
	if (!FITS(obj, cap, "%s/rt-%016llx.o", cache, (unsigned long long)h)) return too_long(cache);
	struct stat sb;
	if (stat(obj, &sb) == 0) return 0;
	/* the temp name carries the pid: two builds of the same source at once (test jobs in parallel) must not share it */
	char *tmp = xfmt("%s.%d.tmp", obj, (int)getpid());
	char *cmd = msvc ? xfmt("%s /c%s %s %s", cc, flags, quoted("%s", src), quoted("/Fo%s", tmp))
	                 : xfmt("%s -c%s %s -o %s", cc, flags, quoted("%s", src), quoted("%s", tmp));
	phase_begin("runtime");
	int rc = run_command(cmd) || move_file(tmp, obj);
	phase_end("");
	if (rc) { remove(tmp); fprintf(stderr, "pomar: compiling the runtime failed:\n  %s\n", cmd); return 1; }
	return 0;
}

static int lib_runtime(Toolchain *tc, int release, int trace, int no_main, const char *tflags, char *obj, size_t cap) {
	const char *flags = tc->msvc
		? xfmt(" /nologo /w%s%s /DPMR_SHARED%s", release ? " /O2 /DPMR_RELEASE" : " /Od /Z7",
		       release && trace ? " /DPMR_TRACE" : "", no_main ? " /DPMR_NO_MAIN" : "")
		: xfmt(" -std=c99 -O2 -w -D_GNU_SOURCE -fPIC -fvisibility=hidden -DPMR_SHARED%s%s%s%s",
		       release ? " -DPMR_RELEASE" : " -g -fno-omit-frame-pointer", release && trace ? " -DPMR_TRACE" : "",
		       no_main ? " -DPMR_NO_MAIN" : "", release && trace ? tflags : "");
	return runtime_obj(tc->cc, tc->msvc, flags, obj, cap);
}

/* --target: the runtime for that platform, with the Makefile's flags for build/rt.o */
static int cross_runtime(Toolchain *tc, char *obj, size_t cap) {
	return runtime_obj(tc->cc, 0, " -std=c99 -O2 -g -fno-omit-frame-pointer -D_GNU_SOURCE", obj, cap);
}

/* --target wasm: the wasm32 runtime, by find_wasm_tools's compiler */
static int wasm_runtime(char *obj, size_t cap) {
	/* A host calling an export can print without ever reaching pmr_start's flush. */
	const char *flags = xfmt(" -O2 -ffreestanding -nostdlibinc %s%s", quoted("-I%s/../rt/wasm/include", exe_dir),
	                         export_decls.n ? " -DPMR_SHARED" : "");
	return runtime_obj(wasm_cc, 0, flags, obj, cap);
}

/* The headers a C file includes with "...", found beside the file or in its include folders, hashed
   into h with the ones they include: a cached object is stale when a header changes. Each header's
   hash is kept for the build, so a library of many files reads its headers once. A path with no file is
   kept too (found = 0): every file of a library probes the same folders for the same inner.h. */
typedef struct { char *path; u64 h; int found; } HeaderHash;
static VEC(HeaderHash) header_hashes;
static u64 hash_includes(const char *src, u32 len, const char *fdir, char **idirs, int nid, u64 h, int depth) {
	if (depth > 16) return h;
	for (u32 i = 0; i < len;) {
		u32 e = i;
		while (e < len && src[e] != '\n') e++;
		u32 k = i;
		while (k < e && (src[k] == ' ' || src[k] == '\t')) k++;
		if (k < e && src[k] == '#') {
			k++;
			while (k < e && (src[k] == ' ' || src[k] == '\t')) k++;
			if (e - k > 7 && !memcmp(src + k, "include", 7)) {
				k += 7;
				while (k < e && (src[k] == ' ' || src[k] == '\t')) k++;
				u32 q = k + 1;
				while (q < e && src[q] != '"') q++;
				if (k < e && src[k] == '"' && q < e) {
					for (int di = -1; di < nid; di++) {
						char path[PATH_MAX];
						snprintf(path, sizeof path, "%s/%.*s", di < 0 ? fdir : idirs[di], (int)(q - k - 1), src + k + 1);
						norm_path(path);
						u32 j = 0;
						while (j < header_hashes.n && strcmp(header_hashes.v[j].path, path)) j++;
						if (j < header_hashes.n && !header_hashes.v[j].found) continue;
						if (j < header_hashes.n) { h = fnv64(&header_hashes.v[j].h, 8, h); break; }
						u32 n; char *t = read_file(path, &n);
						HeaderHash hh = {xstrdup(path), 0, t != NULL};
						vpush(header_hashes, hh);   /* a header that includes itself stops here */
						if (!t) continue;
						char *d = dir_of(path);
						u64 x = hash_includes(t, n, d, idirs, nid, fnv64(t, n, 1469598103934665603ull), depth + 1);
						free(d); free(t);
						header_hashes.v[j].h = x;
						h = fnv64(&x, 8, h);
						break;
					}
				}
			}
		}
		i = e + 1;
	}
	return h;
}

/* ---- child processes: a shell command, or a program with its arguments ---- */

/* how a child ended: by exit with a code, or by a signal (on Windows, a crash status) */
typedef struct { int exited, code, sig; } Ended;

#ifdef _WIN32
/* one command line from the arguments, quoted the way a C runtime splits it again */
static char *win_cmdline(char **av) {
	size_t cap = 2;
	for (int i = 0; av[i]; i++) cap += strlen(av[i]) * 2 + 3;
	char *line = xcalloc(cap), *end = line;
	for (int i = 0; av[i]; i++) {
		if (i) *end++ = ' ';
		end = win_arg(end, av[i]);
	}
	return line;
}

/* starts the command line; with out_file the child's output goes there and it reads nothing */
static Proc win_spawn(const char *cmdline, const char *out_file) {
	STARTUPINFOA si; memset(&si, 0, sizeof si); si.cb = sizeof si;
	PROCESS_INFORMATION pi;
	HANDLE in = INVALID_HANDLE_VALUE, out = INVALID_HANDLE_VALUE;
	if (out_file) {
		SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
		in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
		out = CreateFileA(out_file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (out == INVALID_HANDLE_VALUE) { if (in != INVALID_HANDLE_VALUE) CloseHandle(in); return NO_PROC; }
		si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = in; si.hStdOutput = out; si.hStdError = out;
	}
	char *line = xstrdup(cmdline);   /* CreateProcess may edit it */
	BOOL ok = CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
	free(line);
	if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
	if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
	if (!ok) return NO_PROC;
	CloseHandle(pi.hThread);
	return pi.hProcess;
}
#endif

/* starts a build command without waiting */
static Proc spawn_command(const char *cmd) {
#ifdef _WIN32
	/* sh says "not found" for a missing cc; CreateProcess says nothing */
	Proc p = win_spawn(cmd, NULL);
	if (p == NO_PROC) fprintf(stderr, "pomar: cannot start (not on PATH?): %.300s\n", cmd);
	return p;
#else
	pid_t pid = fork();
	if (pid == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
	return pid;
#endif
}

#ifndef _WIN32
static Proc wait_posix(Proc pid, Ended *e) {
	int st;
	Proc done;
	do done = waitpid(pid, &st, 0); while (done < 0 && errno == EINTR);
	memset(e, 0, sizeof *e);
	if (done < 0) return NO_PROC;
	e->exited = WIFEXITED(st);
	e->code = e->exited ? WEXITSTATUS(st) : -1;
	e->sig = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
	return done;
}
#endif

/* waits for the child; false when there was none to wait for */
static int wait_proc(Proc p, Ended *e) {
	if (p == NO_PROC) { memset(e, 0, sizeof *e); return 0; }
#ifdef _WIN32
	WaitForSingleObject(p, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(p, &code);
	CloseHandle(p);
	e->exited = code < 0xC0000000u;   /* an NTSTATUS: the program crashed */
	e->code = (int)code; e->sig = e->exited ? 0 : (int)code;
	return 1;
#else
	return wait_posix(p, e) != NO_PROC;
#endif
}

/* The generated-C compilers are the driver's only outstanding children here. */
static u32 wait_compiler(Proc *procs, u32 n, Ended *e) {
	if (n > 1) {
#ifdef _WIN32
		DWORD slot = WaitForMultipleObjects(n, procs, FALSE, INFINITE) - WAIT_OBJECT_0;
		if (slot < n) { wait_proc(procs[slot], e); return slot; }
#else
		Proc done = wait_posix(-1, e);
		for (u32 i = 0; i < n; i++) if (procs[i] == done) return i;
#endif
	}
	wait_proc(procs[0], e);
	return 0;
}
/* a finished child that did what it was asked */
static int ended_ok(Ended *e) { return e->exited && e->code == 0; }

/* cl names each source file it compiles on stdout, where its errors go too: its output goes to log, and
   show_cl_output passes on all but those names. Elsewhere the command runs as spawn_command runs it. */
static Proc spawn_cl(const char *cmd, const char *log) {
#ifdef _WIN32
	Proc p = win_spawn(cmd, log);
	if (p == NO_PROC) fprintf(stderr, "pomar: cannot start (not on PATH?): %.300s\n", cmd);
	return p;
#else
	(void)log;
	return spawn_command(cmd);
#endif
}
static void show_cl_output(const char *log) {
#ifdef _WIN32
	FILE *f = fopen(log, "rb");
	if (!f) return;
	char line[4096];
	while (fgets(line, sizeof line, f)) {
		size_t n = strcspn(line, "\r\n");
		/* the echo is a bare file name: a message has a colon and spaces */
		int echo = n > 2 && !memchr(line, ':', n) && !memchr(line, ' ', n) &&
			((n > 2 && !memcmp(line + n - 2, ".c", 2)) || (n > 4 && !memcmp(line + n - 4, ".cpp", 4)));
		if (!echo) fputs(line, stdout);
	}
	fclose(f);
	fflush(stdout);
	remove(log);
#else
	(void)log;
#endif
}
static int run_cl(const char *cmd, const char *log) {
	Ended e;
	int ok = wait_proc(spawn_cl(cmd, log), &e) && ended_ok(&e);
	show_cl_output(log);
	return !ok;
}

/* runs a build command and waits; 0 when it did what it was asked */
static int run_command(const char *cmd) {
#ifdef _WIN32
	Ended e;
	return !wait_proc(spawn_command(cmd), &e) || !ended_ok(&e);
#else
	return system(cmd) != 0;
#endif
}

#ifndef _WIN32
/* a word list as quoted() writes it, back into its words; 0 when it holds something else */
static int unquote_words(const char *s, StrList *out) {
	Text w = {0};
	while (*s) {
		while (*s == ' ') s++;
		if (!*s) break;
		w.n = 0; if (w.s) w.s[0] = 0;
		for (; *s && *s != ' '; s++) {
			if (*s == '\'') {
				const char *e = strchr(s + 1, '\'');
				if (!e) { free(w.s); return 0; }
				text_add(&w, "%.*s", (int)(e - s - 1), s + 1);
				s = e;
			} else if (*s == '\\') {
				if (!s[1]) { free(w.s); return 0; }
				text_add(&w, "%c", *++s);
			} else text_add(&w, "%c", *s);
		}
		list_push(out, text_str(&w));
	}
	free(w.s);
	return 1;
}
#endif

#ifdef __linux__
/* ---- the direct link: a Linux debug build starts ld.mold with what cc would hand it, without sh, cc and collect2 ---- */

/* starts path with argv; its stdout and stderr go to out */
static Proc spawn_to(const char *path, char **argv, FILE *out) {
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, fileno(out), 1);
	posix_spawn_file_actions_adddup2(&fa, fileno(out), 2);
	pid_t pid;
	int bad = posix_spawn(&pid, path, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	return bad ? NO_PROC : pid;
}

/* everything written to f, from its start */
static char *read_back(FILE *f) {
	fflush(f);
	long n = ftell(f);
	char *s = xcalloc(n > 0 ? (size_t)n + 1 : 1);
	rewind(f);
	if (n > 0 && fread(s, 1, (size_t)n, f) != (size_t)n) s[0] = 0;
	return s;
}

/* one argument of a cc -### line: a word, or "..." with backslash escapes; NULL at the line's end */
static char *driver_arg(const char **p) {
	const char *s = *p;
	while (*s == ' ') s++;
	if (!*s || *s == '\n') { *p = s; return NULL; }
	char *a = xcalloc(strlen(s) + 1), *w = a;
	if (*s == '"') {
		for (s++; *s && *s != '"' && *s != '\n'; s++) *w++ = *s == '\\' && s[1] && s[1] != '\n' ? *++s : *s;
		if (*s == '"') s++;
	} else while (*s && *s != ' ' && *s != '\n') *w++ = *s++;
	*p = s;
	return a;
}

/* an unlinked temporary stream inside tmp_dir() */
static FILE *open_tmpfile(void) {
	char tmpl[PATH_MAX];
	if (!FITS(tmpl, sizeof tmpl, "%s/pomar-tmp-XXXXXX", tmp_dir())) {
		too_long(tmp_dir());
		return NULL;
	}
	int fd = mkstemp(tmpl);
	if (fd < 0) { perror("pomar: mkstemp"); return NULL; }
	unlink(tmpl);
	FILE *f = fdopen(fd, "w+b");
	if (!f) { close(fd); return NULL; }
	return f;
}

/* the linker's arguments for a link with mold_flags and --gc-sections, from cc -###: argv[0] is the linker, "@in"
   is where the inputs go and "@out" the output. 0 when cc could not be asked; args left empty when its line is
   not one this understands (then the link stays with cc) */
static int probe_linker(const char *cc, const char *mold, StrList *args) {
	FILE *out = open_tmpfile();
	if (!out) return 0;
	char *argv[] = {(char *)cc, "-###", "-fuse-ld=mold", "-Wl," MOLD_THREADS_4, "-Wl,--gc-sections", "pomar-probe-in.o", "-o", "pomar-probe-out", NULL};
	Ended e;
	int asked = wait_proc(spawn_to(cc, argv, out), &e);
	char *text = read_back(out);
	fclose(out);
	if (!asked) { free(text); return 0; }
	/* gcc's line runs collect2, clang's the linker: the last indented line that has the probe's input */
	StrList line = {0};
	for (const char *p = text; ended_ok(&e) && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p)) {
		if (*p != ' ') continue;
		StrList words = {0};
		int has_in = 0;
		const char *q = p;
		for (char *a; (a = driver_arg(&q)); ) { has_in |= !strcmp(a, "pomar-probe-in.o"); vpush(words, a); }
		if (has_in) { for (u32 i = 0; i < line.n; i++) free(line.v[i]); free(line.v); line = words; }
		else { for (u32 i = 0; i < words.n; i++) free(words.v[i]); free(words.v); }
	}
	free(text);
	if (!line.n) return 1;
	const char *base = strrchr(line.v[0], '/'); base = base ? base + 1 : line.v[0];
	int collect2 = !strcmp(base, "collect2");
	if (!collect2 && strcmp(base, "ld.mold") && strcmp(base, "mold")) return 1;
	/* collect2 takes the LTO plugin and -fuse-ld for itself; the objects of a debug build have no LTO */
	list_push(args, collect2 ? mold : line.v[0]);
	int n_in = 0, n_out = 0;
	for (u32 i = 1; i < line.n; i++) {
		const char *a = line.v[i];
		if (collect2 && !strcmp(a, "-plugin") && i + 1 < line.n) { i++; continue; }
		if (collect2 && (!strncmp(a, "-plugin-opt=", 12) || !strncmp(a, "-fuse-ld=", 9))) continue;
		if (!strcmp(a, "pomar-probe-in.o")) { a = "@in"; n_in++; }
		else if (!strcmp(a, "pomar-probe-out")) { a = "@out"; n_out++; }
		else if (strchr(a, '\n') || strlen(a) >= PATH_MAX || !strcmp(a, "@in") || !strcmp(a, "@out") || !strcmp(a, "end")) n_in = 2;   /* would not survive the cache file */
		list_push(args, a);
	}
	if (n_in != 1 || n_out != 1) { for (u32 i = 0; i < args->n; i++) free(args->v[i]); args->n = 0; }
	return 1;
}

/* the stat of a file the probe depends on, into the key */
static u64 key_file(const char *path, u64 h) {
	char real[PATH_MAX]; struct stat sb;
	if (!realpath(path, real) || stat(real, &sb)) return h ^ 1;
	h = fnv64(real, strlen(real), h);
	long long v[3] = {(long long)sb.st_mtime, (long long)sb.st_size, (long long)sb.st_ino};
	return fnv64(v, sizeof v, h);
}

/* the linker's arguments for this cc and mold (see probe_linker), cached in ~/.cache/pomar/link by what can change
   them; 0 when the link should go through cc */
static StrList *linker_args(void) {
	static StrList args; static int known;
	if (known) return args.n ? &args : NULL;
	known = 1;
	char cc[PATH_MAX], mold[PATH_MAX];
	if (!find_on_path("cc", cc, sizeof cc) || !(find_on_path("ld.mold", mold, sizeof mold) || find_on_path("mold", mold, sizeof mold))) return NULL;
	u64 h = fnv64("pomar link 1", 12, 1469598103934665603ull);
	h = key_file(cc, h); h = key_file(mold, h);
	h = fnv64(mold, strlen(mold), h);
	/* the driver reads these: they add -L folders and change where it finds its parts */
	const char *envs[] = {"LIBRARY_PATH", "GCC_EXEC_PREFIX", "COMPILER_PATH"};
	for (int i = 0; i < 3; i++) { const char *v = getenv(envs[i]); h = fnv64(v ? v : "\1", v ? strlen(v) : 1, h); }
	char dir[PATH_MAX]; cache_dir("link", dir, sizeof dir);
	char *path = xfmt("%s/%016llx", dir, (unsigned long long)h);
	/* the file: "pomar link 1", one argument a line (none when cc's line is not understood), "end" */
	FILE *f = fopen(path, "rb");
	if (f) {
		char line[PATH_MAX + 16];
		int good = fgets(line, sizeof line, f) && !strcmp(line, "pomar link 1\n");
		while (good && fgets(line, sizeof line, f)) {
			size_t n = strlen(line);
			if (!n || line[n - 1] != '\n') { good = 0; break; }
			line[n - 1] = 0;
			if (!strcmp(line, "end")) break;
			list_push(&args, line);
		}
		good = good && !strcmp(line, "end") && fgetc(f) == EOF;
		fclose(f);
		u32 n_in = 0, n_out = 0;
		for (u32 i = 0; i < args.n; i++) { n_in += !strcmp(args.v[i], "@in"); n_out += !strcmp(args.v[i], "@out"); }
		if (good && (!args.n || (n_in == 1 && n_out == 1))) return args.n ? &args : NULL;
		for (u32 i = 0; i < args.n; i++) free(args.v[i]);
		args.n = 0;
	}
	if (!probe_linker(cc, mold, &args)) return NULL;
	/* written whole under a temp name, then renamed: test runs build many programs at once. A cache that
	   cannot be written is asked again next time */
	char *tmp = xfmt("%s.%d.tmp", path, (int)getpid());
	f = fopen(tmp, "wb");
	if (f) {
		fputs("pomar link 1\n", f);
		for (u32 i = 0; i < args.n; i++) fprintf(f, "%s\n", args.v[i]);
		fputs("end\n", f);
		if (fclose(f) || rename(tmp, path)) remove(tmp);
	}
	return args.n ? &args : NULL;
}

/* a library argument cc hands its linker as it is: -lname, or the path of an object or a library */
static int plain_link_input(const char *a) {
	if (!strncmp(a, "-l", 2)) return a[2] != 0;
	if (a[0] == '-' || !a[0]) return 0;
	const char *dot = strrchr(a, '.');
	if (dot && (!strcmp(dot, ".o") || !strcmp(dot, ".a") || !strcmp(dot, ".so"))) return 1;
	const char *so = strstr(a, ".so.");   /* libfoo.so.1.2 */
	return so && so[4] && strspn(so + 4, "0123456789.") == strlen(so + 4);
}

/* links inputs (objects, then libs in quoted() form) into exe with ld.mold, given what cc -### says it would run
   (more_threads swaps the template's four threads for eight, see more_mold_threads).
   The command line when it linked; NULL when it did not, and then nothing was shown: cc links and reports */
static char *link_directly(const StrList *inputs, const char *libs, const char *exe, int more_threads) {
	StrList *tmpl = linker_args();
	if (!tmpl) return NULL;
	StrList extra = {0};
	if (!unquote_words(libs, &extra)) return NULL;
	for (u32 i = 0; i < extra.n; i++) if (!plain_link_input(extra.v[i])) return NULL;
	VEC(char *) av = {0};
	/* Substitute on launch so the cached cc argv still serves both workloads and older drivers. */
	for (u32 i = 0; i < tmpl->n; i++) {
		if (!strcmp(tmpl->v[i], "@out")) vpush(av, (char *)exe);
		else if (!strcmp(tmpl->v[i], "@in")) {
			for (u32 k = 0; k < inputs->n; k++) vpush(av, inputs->v[k]);
			for (u32 k = 0; k < extra.n; k++) vpush(av, extra.v[k]);
		} else vpush(av, more_threads && !strcmp(tmpl->v[i], MOLD_THREADS_4) ? "--thread-count=8" : tmpl->v[i]);
	}
	vpush(av, (char *)NULL);
	FILE *out = open_tmpfile();
	if (!out) return NULL;
	Ended e;
	int ok = wait_proc(spawn_to(av.v[0], av.v, out), &e) && ended_ok(&e);
	char *said = read_back(out);
	fclose(out);
	if (!ok) { free(said); return NULL; }
	fputs(said, stderr);   /* mold's warnings, as cc would have let through */
	free(said);
	Text cmd = {0};
	for (u32 i = 0; av.v[i]; i++) text_add(&cmd, "%s%s", i ? " " : "", quoted("%s", av.v[i]));
	return cmd.s;
}
#endif

/* ---- file name patterns ---- */

#ifdef _WIN32
/* FindFirstFile matches short names too (a *.c pattern takes foo.cpp): the long name against the pattern, case-insensitively */
static int wild_match(const char *pat, const char *name) {
	for (; *pat; pat++, name++) {
		if (*pat == '*') { for (; *name; name++) if (wild_match(pat + 1, name)) return 1; return wild_match(pat + 1, name); }
		if (!*name || (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*name))) return 0;
	}
	return !*name;
}
#endif
#ifdef _WIN32
/* the files under dir that match the rest of the pattern, one path part at a time; a part with a
   wildcard lists the folder, and only the last part names files */
static void win_glob(const char *dir, const char *rest, StrList *out) {
	const char *slash = strchr(rest, '/');
	size_t n = slash ? (size_t)(slash - rest) : strlen(rest);
	char part[PATH_MAX]; snprintf(part, sizeof part, "%.*s", (int)n, rest);
	char path[PATH_MAX];
	if (!strpbrk(part, "*?")) {
		snprintf(path, sizeof path, "%s%s%s", dir, *dir ? "/" : "", part);
		struct stat sb;
		if (stat(path, &sb)) return;
		if (slash) win_glob(path, slash + 1, out);
		else if (!S_ISDIR(sb.st_mode)) list_push(out, path);
		return;
	}
	snprintf(path, sizeof path, "%s%s*", dir, *dir ? "/" : "");
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(path, &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do {
		int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (fd.cFileName[0] == '.' || is_dir != (slash != NULL) || !wild_match(part, fd.cFileName)) continue;
		snprintf(path, sizeof path, "%s%s%s", dir, *dir ? "/" : "", fd.cFileName);
		if (slash) win_glob(path, slash + 1, out); else list_push(out, path);
	} while (FindNextFileA(h, &fd));
	FindClose(h);
}
#endif
/* the files a pattern names, in name order, as glob(3) finds them */
static u32 glob_files(const char *folder, const char *pattern, StrList *out) {
	u32 start = out->n;
#ifdef _WIN32
	/* a drive or root keeps its place in front of the first part */
	const char *rest = xfmt("%s/%s", folder, pattern); char dir[PATH_MAX] = "";
	if (rest[0] == '/') { strcpy(dir, "/"); rest++; }
	else if (rest[0] && rest[1] == ':' && rest[2] == '/') { snprintf(dir, sizeof dir, "%.2s", rest); rest += 3; }
	win_glob(dir, rest, out);
	qsort(out->v + start, out->n - start, sizeof *out->v, cmp_str);
#else
	/* Only the directive is a pattern. Brackets and other glob characters in the module's directory are literal. */
	char *path = xrealloc(NULL, 2 * strlen(folder) + strlen(pattern) + 2), *w = path;
	for (const char *p = folder; *p; p++) {
		if (strchr("*?[\\", *p)) *w++ = '\\';
		*w++ = *p;
	}
	*w++ = '/'; strcpy(w, pattern);
	glob_t g = {0};
	int rc = glob(path, 0, NULL, &g);
	free(path);
	if (rc != 0) { globfree(&g); return 0; }
	for (size_t f = 0; f < g.gl_pathc; f++) list_push(out, g.gl_pathv[f]);
	globfree(&g);
#endif
	return out->n - start;
}

/* ---- #c_source, the build itself ---- */

/* one C file to compile: the command, and the temp name its object has until it is whole */
typedef struct { char *cmd, *tmp, *obj; Proc proc; } CJob;

/* the compiles of a build: jobs[ended..started) are running, at most cap at once */
typedef struct { VEC(CJob) jobs; u32 started, ended, cap; const char *cc; } CSources;   /* cc: the compiler's command, as the jobs start it */

/* Starts a compile without sh and without forking this process, which is large by now: cc and its words go to
   posix_spawnp as they are. A CC with shell syntax in it, or a spawn that fails, goes through spawn_command,
   so the errors stay sh's. cmd is words as quoted() writes them. */
static Proc spawn_cc(const char *cmd, const char *cc) {
#ifdef _WIN32
	(void)cc;
	return spawn_command(cmd);
#else
	StrList words = {0};
	pid_t pid = NO_PROC;
	if (!strpbrk(cc, "$`;&|<>()*?~#!\"\t\n") && unquote_words(cmd, &words) && words.n) {
		char **argv = xcalloc(sizeof *argv * (words.n + 1));
		memcpy(argv, words.v, sizeof *argv * words.n);
		if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) pid = NO_PROC;
		free(argv);
	}
	for (u32 i = 0; i < words.n; i++) free(words.v[i]);
	free(words.v);
	return pid != NO_PROC ? pid : spawn_command(cmd);
#endif
}

/* starts compiles until cap are running or none is left */
static void pump_c_sources(Toolchain *tc, CSources *cs) {
	while (cs->started < cs->jobs.n && cs->started - cs->ended < cs->cap) {
		CJob *job = &cs->jobs.v[cs->started++];
		job->proc = tc->msvc ? spawn_cl(job->cmd, xfmt("%s.log", job->tmp)) : spawn_cc(job->cmd, cs->cc);
	}
}

/* The host's BearSSL and GL loader, built by make beside this pomar: linked as they are, not hashed and compiled
   from the std and vendor C files. Only for the build make's flags fit: the host C compiler, not a library archive
   (ar would take the .a as a member). NULL when the directive is not one of those or the file is missing. */
static const char *prebuilt_c_source(const char *mdir, const char *pattern) {
	static const struct { const char *folder, *pattern, *file; } known[] = {
		{"std", "c/bearssl/src/*/*.c", "libbearssl.a"}, {"vendor", "gl/loader.c", "gl_loader.o"} };
	for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
		if (strcmp(pattern, known[i].pattern)) continue;
		char home[PATH_MAX], file[PATH_MAX];
		if (!FITS(home, sizeof home, "%s/../%s", exe_dir, known[i].folder) || !FITS(file, sizeof file, "%s/%s", exe_dir, known[i].file)) return NULL;
		norm_path(home);
		struct stat pb;
		if (strcmp(mdir, home) || stat(file, &pb) != 0) return NULL;
		/* the sources it was built from, newer than it: make has not rebuilt it yet */
		const char *deps[2] = {NULL, NULL};
		if (!strcmp(known[i].file, "gl_loader.o")) deps[0] = "gl/loader.c";
		else { deps[0] = "c/bearssl/inc/bearssl.h"; deps[1] = "c/bearssl/src/inner.h"; }
		for (int k = 0; k < 2 && deps[k]; k++) {
			char src[PATH_MAX]; struct stat sb;
			if (!FITS(src, sizeof src, "%s/%s", mdir, deps[k]) || stat(src, &sb) != 0 || sb.st_mtime > pb.st_mtime) return NULL;
		}
		return xstrdup(file);
	}
	return NULL;
}

/* Hashes every #c_source file, appends its object to objs and starts compiling what the cache lacks, up to cs->cap at
   a time. This runs before code generation so the C compiles overlap it; wait_c_sources ends them. prebuilt: the
   host objects make built may stand in for the std and vendor C files. 0, or 1 after an error */
static int start_c_sources(Toolchain *tc, int wasm, int release, int prebuilt, Text *objs, CSources *cs) {
	char cache[PATH_MAX]; cache_dir("c", cache, sizeof cache);
	prebuilt = prebuilt && !tc->msvc && !build_archive && !getenv("POMAR_NO_PREBUILT");
	cs->cc = wasm ? wasm_cc : tc->cc;
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		char *mdir = dir_of(mods.v[mi].path);
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY || NX(d) != LIB_C_SOURCE) continue;
			const char *only = NULL;
			Text flag_text = {0};
			StrList idirs = {0};
			int has_define = 0;
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) {
				const char *key = str_of(extra.v[rec + 1 + 2 * k]), *val = str_of(extra.v[rec + 2 + 2 * k]);
				if (!strcmp(key, "only")) only = val;
				else if (!strcmp(key, "include")) {
					text_add(&flag_text, " %s", quoted(tc->msvc ? "/I%s/%s" : "-I%s/%s", mdir, val));
					vpush(idirs, xfmt("%s/%s", mdir, val));
				}
				else if (!strcmp(key, "define")) { has_define = 1; text_add(&flag_text, " %s", quoted(tc->msvc ? "/D%s" : "-D%s", val)); }
			}
			if (!only_matches(only)) continue;
			/* a section per function, so the link drops what the program never calls */
			if (!wasm) text_add(&flag_text, "%s", tc->msvc ? " /Gy" : " -ffunction-sections -fdata-sections");
			/* after the system's own headers, so Homebrew's never stand in for the SDK's */
			if (!wasm && tc->brew) text_add(&flag_text, " %s", quoted("-idirafter%s/include", tc->brew));
			if ((build_shared || build_archive) && !tc->msvc && !wasm) text_add(&flag_text, " -fPIC");
			const char *flags = text_str(&flag_text);
			const char *pattern = str_of(NA(d));
			const char *ready = prebuilt && !has_define ? prebuilt_c_source(mdir, pattern) : NULL;
			if (ready) {
				/* in directive order, so tls.o still comes before libbearssl.a: GNU ld takes an archive's members for what is undefined so far */
				text_add(objs, " %s", quoted("%s", ready));
				free((char *)ready);
				continue;
			}
			StrList files = {0};
			if (!glob_files(mdir, pattern, &files)) { error_at(NT(d), "no C file matches %s/%s", mdir, pattern); continue; }
			for (u32 f = 0; f < files.n; f++) {
				const char *cfile = files.v[f];
				u32 len; char *src = read_file(cfile, &len);
				if (!src) { error_at(NT(d), "cannot read %s", cfile); continue; }
				/* C++ needs a set standard: Apple's clang and MSVC default to C++14, gcc to gnu++17 */
				const char *ext = strrchr(cfile, '.');
				int cxx = ext && (!strcmp(ext, ".cpp") || !strcmp(ext, ".cc") || !strcmp(ext, ".cxx"));
				/* the object depends on the source, the flags, the compiler and the mode */
				const char *mode = wasm ? "wasm" : release ? "release" : "debug";
				u64 h = fnv64(src, len, 1469598103934665603ull);
				h = fnv64(flags, strlen(flags), h); const char *cc = wasm ? wasm_cc : tc->cc; h = fnv64(cc, strlen(cc), h); h = fnv64(mode, strlen(mode), h);
				h = fnv64(cfile, strlen(cfile), h);
				if (cxx) h = fnv64("c++17", 5, h);
				char *fdir = dir_of(cfile);
				h = hash_includes(src, len, fdir, idirs.v, (int)idirs.n, h, 0);
				free(fdir); free(src);
				char *obj = xfmt("%s/%016llx.o", cache, (unsigned long long)h);
				text_add(objs, " %s", quoted("%s", obj));
				struct stat sb;
				if (stat(obj, &sb) == 0) continue;  /* cached */
				/* compiled under a temp name, moved into place once whole */
				CJob job = {NULL, xfmt("%s.%d.tmp", obj, (int)getpid()), obj, NO_PROC};
				const char *qfile = quoted("%s", cfile), *qtmp = quoted("%s", job.tmp);
				if (wasm)
					job.cmd = xfmt("%s -O2 -w -ffreestanding -nostdlibinc %s%s -c %s -o %s",
						wasm_cc, quoted("-I%s/../rt/wasm/include", exe_dir), flags, qfile, qtmp);
				else if (tc->msvc)
					job.cmd = xfmt("%s /nologo %s /D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_DEPRECATE /c %s%s %s %s",
						tc->cc, cxx ? "/std:c++17 /EHsc" : "/std:clatest", release ? "/O2" : "/Od /Z7", flags, qfile, quoted("/Fo%s", job.tmp));
				else
					job.cmd = xfmt("%s -c %s -w%s%s %s -o %s",
						tc->cc, release ? "-O2" : "-O0 -g", cxx ? " -std=gnu++17" : "", flags, qfile, qtmp);
				vpush(cs->jobs, job);
			}
			for (u32 f = 0; f < files.n; f++) free(files.v[f]);
			free(files.v);
			for (u32 k = 0; k < idirs.n; k++) free(idirs.v[k]);
			free(idirs.v);
		}
		free(mdir);
	}
	if (n_errors) return 1;
	pump_c_sources(tc, cs);
	return 0;
}

/* Waits for the compiles to end and moves each object into place; 1 when one failed. abandon: the build stopped
   (code generation failed): no new compile starts, and no temp file is left behind. */
static int wait_c_sources(Toolchain *tc, CSources *cs, int abandon) {
	if (abandon) cs->jobs.n = cs->started;
	if (!cs->jobs.n) return 0;
	if (!abandon) phase_begin("C sources");
	int failed = 0;
	while (cs->ended < cs->jobs.n) {
		pump_c_sources(tc, cs);
		CJob *job = &cs->jobs.v[cs->ended++];   /* the oldest: pump started at least this one */
		Ended e;
		wait_proc(job->proc, &e);
		if (tc->msvc) show_cl_output(xfmt("%s.log", job->tmp));
		if (ended_ok(&e) && !move_file(job->tmp, job->obj)) continue;
		remove(job->tmp);
		if (abandon) continue;
		phase_break();
		fprintf(stderr, "pomar: compiling C failed:\n  %s\n", job->cmd);
		failed = 1;
	}
	if (!abandon) phase_end("");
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
	if (real_path(src, a) && real_path(dst, b) && !strcmp(a, b)) return 0;
	u32 n; char *d = read_file(src, &n);
	if (!d) { fprintf(stderr, "pomar: cannot read %s\n", src); return 1; }
	int r = write_all(dst, d, n);
	free(d);
	return r;
}

/* a --preload path, and the files under it: the program opens them by these paths */
static int preload_walk(const char *path, StrList *out) {
	struct stat st;
	if (stat(path, &st) != 0) { fprintf(stderr, "pomar: --preload %s: no such file or directory\n", path); return 1; }
	if (!S_ISDIR(st.st_mode)) { list_push(out, path); return 0; }
	StrList names = {0};
	if (!dir_names(path, &names)) { fprintf(stderr, "pomar: cannot open directory %s\n", path); return 1; }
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
		else if (c < 0x20 || c == '<' || c == '>' || c == '&') {
			int w = snprintf(out + k, cap - k, "\\u%04x", c);
			if (w > 0) k += (size_t)w < cap - k ? (size_t)w : cap - k - 1;
		}
		else out[k++] = (char)c;
	}
	out[k++] = '"'; out[k] = 0;
}

/* the #js_source files of the program, absolute and each once, in the order the directives are met */
static void js_sources(StrList *out) {
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY || NX(d) != LIB_JS_SOURCE) continue;
			const char *rel = str_of(NA(d));
			char *mdir = dir_of(mods.v[mi].path);
			char *path = rel[0] == '/' ? xstrdup(rel) : xfmt("%s/%s", mdir, rel);
			char abs[PATH_MAX];
			int seen = !real_path(path, abs);   /* the parser saw it there; gone now, it fails as a missing import */
			for (u32 k = 0; k < out->n && !seen; k++) seen = !strcmp(out->v[k], abs);
			if (!seen) list_push(out, abs);
			free(path); free(mdir);
		}
	}
}

/* a path as a URL's path: what is not a letter, digit or -._~/: becomes %XX */
static void url_path(char *out, size_t cap, const char *s) {
	size_t k = 0;
	for (; *s && k + 4 < cap; s++) {
		unsigned char c = (unsigned char)*s;
		if (isalnum(c) || strchr("-._~/:", c)) out[k++] = (char)c;
		else k += (size_t)snprintf(out + k, cap - k, "%%%02X", c);
	}
	out[k] = 0;
}

/* the JS module from, written as to, and every module it imports by a './' path to the same place beside to, and
   theirs; done lists what is written, so a module two files import is one. The page serves only its folder, so a
   '../' import is an error. The scan reads quoted text, not JS: a './' string that is not an import is copied too */
static int copy_js(const char *from, const char *to, StrList *done) {
	for (u32 i = 0; i < done->n; i++) if (!strcmp(done->v[i], to)) return 0;
	list_push(done, to);
	char a[PATH_MAX], b[PATH_MAX];
	if (real_path(from, a) && real_path(to, b) && !strcmp(a, b)) return 0;
	u32 n; char *text = read_file(from, &n);
	if (!text) { fprintf(stderr, "pomar: cannot read %s\n", from); return 1; }
	int bad = write_all(to, text, n);
	char *fdir = dir_of(from), *tdir = dir_of(to);
	for (char *p = text; !bad && (p = strstr(p, "./")); p += 2) {
		if (p == text) continue;
		char q = p[-1];
		if (q == '.' && p - 1 > text && (p[-2] == '\'' || p[-2] == '"')) {
			char *e = strchr(p, p[-2]);
			fprintf(stderr, "pomar: #js_source: %s imports %.*s, outside its folder\n", from, e && e - p < 200 ? (int)(e - p + 1) : 3, p - 1);
			bad = 1; break;
		}
		if (q != '\'' && q != '"') continue;
		char *e = strchr(p, q);
		if (!e || e - p > 200 || e[-1] == '/' || memchr(p, '\n', (size_t)(e - p))) continue;   /* './' alone names no file */
		char mod[256]; snprintf(mod, sizeof mod, "%.*s", (int)(e - p - 2), p + 2);
		char src[PATH_MAX], dst[PATH_MAX];
		if (!FITS(src, sizeof src, "%s/%s", fdir, mod)) { bad = too_long(fdir); break; }
		if (!FITS(dst, sizeof dst, "%s/%s", tdir, mod)) { bad = too_long(tdir); break; }
		bad = copy_js(src, dst, done);
	}
	free(fdir); free(tdir); free(text);
	return bad;
}

/* --target web: libs.js is the runtime's rt/wasm/libs.js, and every module it imports. With #js_source files it is
   written as libs_rt.js, and libs.js is made to list it first, then the program's: a library later in the list
   replaces an import of the same name. A source folder is copied to js/<k>/, k counting folders, so files of one
   folder that import one helper share it */
static int write_web_libs(const char *outdir, const StrList *js) {
	char src[PATH_MAX], dst[PATH_MAX];
	StrList done = {0}, dirs = {0};
	if (!FITS(src, sizeof src, "%s/../rt/wasm/libs.js", exe_dir)) return too_long(exe_dir);
	if (!FITS(dst, sizeof dst, "%s/%s", outdir, js->n ? "libs_rt.js" : "libs.js")) return too_long(outdir);
	if (copy_js(src, dst, &done)) return 1;
	if (!js->n) return 0;
	Text list = {0};
	text_add(&list, "import rt from './libs_rt.js';\n");
	for (u32 i = 0; i < js->n; i++) {
		char *dir = dir_of(js->v[i]);
		u32 k = 0;
		while (k < dirs.n && strcmp(dirs.v[k], dir)) k++;
		if (k == dirs.n) list_push(&dirs, dir);
		free(dir);
		const char *base = strrchr(js->v[i], '/') + 1;
		if (!FITS(dst, sizeof dst, "%s/js/%u/%s", outdir, k, base)) return too_long(outdir);
		if (copy_js(js->v[i], dst, &done)) return 1;
		char url[PATH_MAX * 3]; url_path(url, sizeof url, base);
		text_add(&list, "import p%u from './js/%u/%s';\n", i, k, url);
	}
	text_add(&list, "export default [...rt");
	for (u32 i = 0; i < js->n; i++) text_add(&list, ", p%u", i);
	text_add(&list, "];\n");
	snprintf(dst, sizeof dst, "%s/libs.js", outdir);
	return write_all(dst, text_str(&list), list.n);
}

/* --target wasm: prog.libs.mjs lists the #js_source files by file:// URL, for host.mjs, which has the runtime's
   libraries already. A program without any gets none, and an earlier build's is removed */
static int write_wasm_libs(const char *exe, const StrList *js) {
	char path[PATH_MAX + 16]; wasm_libs_path(exe, path, sizeof path);
	if (!js->n) { remove(path); return 0; }
	Text list = {0};
	for (u32 i = 0; i < js->n; i++) {
		char url[PATH_MAX * 3]; url_path(url, sizeof url, js->v[i]);
		text_add(&list, "import p%u from 'file://%s%s';\n", i, js->v[i][0] == '/' ? "" : "/", url);
	}
	text_add(&list, "export default [");
	for (u32 i = 0; i < js->n; i++) text_add(&list, "%sp%u", i ? ", " : "", i);
	text_add(&list, "];\n");
	return write_all(path, text_str(&list), list.n);
}

/* outdir/pomar.js (core.mjs, then web.mjs), libs.js and the modules it imports, index.html, and the preloaded files */
/* the page's title: the program's name, and for a main.pmr built as a file the name of the folder it is the main of */
static void web_title(const char *file, const char *name, char *out, size_t cap) {
	char real[PATH_MAX];
	snprintf(out, cap, "%s", name);
	if (strcmp(name, "main") || !file || !real_path(file, real)) return;
	char *slash = strrchr(real, '/');
	if (!slash || slash == real) return;
	*slash = 0;
	const char *dir = strrchr(real, '/');
	if (dir && dir[1]) snprintf(out, cap, "%s", dir + 1);
}
/* text put in the page as it is: a name may hold & or < */
static void html_text(char *out, size_t cap, const char *s) {
	size_t n = 0;
	for (; *s && n + 6 < cap; s++) {
		const char *e = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : NULL;
		if (e) { memcpy(out + n, e, strlen(e)); n += strlen(e); } else out[n++] = *s;
	}
	out[n] = 0;
}

static int write_web(const char *outdir, const char *name, const char *title, const StrList *js_files, char **preloads, int npre) {
	char src[PATH_MAX], dst[PATH_MAX];
	u32 n1, n2;
	if (!FITS(src, sizeof src, "%s/../rt/wasm/core.mjs", exe_dir)) return too_long(exe_dir);
	char *core = read_file(src, &n1);
	if (!FITS(src, sizeof src, "%s/../rt/wasm/web.mjs", exe_dir)) return too_long(exe_dir);
	char *web = read_file(src, &n2);
	if (!core || !web) { fprintf(stderr, "pomar: cannot read the web runtime in %s/../rt/wasm\n", exe_dir); return 1; }
	char *js = xrealloc(NULL, (size_t)n1 + n2 + 1);
	memcpy(js, core, n1); memcpy(js + n1, web, n2);
	snprintf(dst, sizeof dst, "%s/pomar.js", outdir);
	if (write_all(dst, js, (size_t)n1 + n2)) return 1;
	if (write_web_libs(outdir, js_files)) return 1;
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
	Text list = {0};
	for (u32 i = 0; i < files.n; i++) {
		if (!FITS(dst, sizeof dst, "%s/%s", outdir, files.v[i])) return too_long(files.v[i]);
		if (copy_to(files.v[i], dst)) return 1;
		char j[PATH_MAX * 6 + 4]; json_str(j, sizeof j, files.v[i]);
		text_add(&list, "%s%s", i ? ", " : "", j);
	}
	char wasm[PATH_MAX], wj[PATH_MAX * 6 + 4], tt[3200];
	snprintf(wasm, sizeof wasm, "%s.wasm", name); json_str(wj, sizeof wj, wasm);
	html_text(tt, sizeof tt, title);
	char *html = xfmt(
		"<!doctype html>\n<html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
		"<title>%s</title>\n"
		"<link rel=\"icon\" href=\"data:,\">\n"   /* no icon: the browser would ask the server for /favicon.ico */
		"<style>html, body { margin: 0; height: 100%%; overflow: hidden; background: #000; }\n"
		"canvas { display: block; width: 100vw; height: 100vh; outline: none; touch-action: none; }\n"
		"#panic { display: none; position: fixed; inset: 0; margin: 0; padding: 16px; overflow: auto; background: #200; color: #f88; font: 14px/1.4 monospace; white-space: pre-wrap; }</style>\n"
		"</head><body><canvas tabindex=\"0\"></canvas><pre id=\"panic\"></pre>\n"
		"<script type=\"module\">import { run } from './pomar.js'; run({ wasm: %s, preload: [%s] });</script>\n"
		"</body></html>\n", tt, wj, text_str(&list));
	snprintf(dst, sizeof dst, "%s/index.html", outdir);
	return write_all(dst, html, strlen(html));
}

static double now_ms(void);

/* the command that runs the program av[0] with av[1..]: wasm under node; another machine's
   program under wine or qemu, which this machine may not have */
static char **program_argv(char **av, int wasm, const Target *cross, const char **runner) {
	int argc = 0; while (av[argc]) argc++;
	*runner = NULL;
	if (wasm) {
		char *host = xfmt("%s/../rt/wasm/host.mjs", exe_dir);
		char **nav = xcalloc(sizeof(char *) * (size_t)(argc + 4));
		/* the program's recursion uses V8's stack; give it most of the 8 MB main thread */
		int j = 0; nav[j++] = "node"; nav[j++] = "--stack-size=7800"; nav[j++] = host;
		for (int i = 0; av[i]; i++) nav[j++] = av[i];
		*runner = "node";
		return nav;
	}
	if (is_android(cross)) {
		/* on a device or emulator adb reaches: rt/android/adb-run.sh copies it over and runs it there */
		char **nav = xcalloc(sizeof(char *) * (size_t)(argc + 3));
		int j = 0; nav[j++] = "sh"; nav[j++] = xfmt("%s/../rt/android/adb-run.sh", exe_dir);
		for (int i = 0; av[i]; i++) nav[j++] = av[i];
		*runner = "sh";
		return nav;
	}
	if (cross) {
		*runner = cross->tos == TYG_OS_WINDOWS ? "wine" : cross->arch == TYG_ARCH_ARM64 ? "qemu-aarch64" : "qemu-x86_64";
		char **nav = xcalloc(sizeof(char *) * (size_t)(argc + 3));
		int j = 0; nav[j++] = (char *)*runner;
		for (int i = 0; av[i]; i++) nav[j++] = av[i];
		return nav;
	}
	return av;
}

/* starts the program av[0] with av[1..]; with out_file its output is written there and it reads nothing */
static Proc spawn_program(char **av, int wasm, const Target *cross, const char *out_file) {
	const char *runner;
	char node[PATH_MAX];
	if (wasm && !find_on_path("node", node, sizeof node)) {
		fprintf(stderr, "pomar: --target wasm runs the program with Node.js, which is not on PATH: install node (https://nodejs.org), or build it with pomar build\n");
		return NO_PROC;
	}
	char **nav = program_argv(av, wasm, cross, &runner);
#ifdef _WIN32
	if (cross) { fprintf(stderr, "pomar: a %s program can't run on this machine\n", cross->name); return NO_PROC; }
	char *line = win_cmdline(nav);
	Proc p = win_spawn(line, out_file);
	if (p == NO_PROC) fprintf(stderr, "pomar: cannot start %s\n", nav[0]);
	free(line);
	return p;
#else
	pid_t pid = fork();
	if (pid < 0) { perror("pomar: fork"); return NO_PROC; }
	if (pid == 0) {
		if (out_file) {
			int nul = open("/dev/null", O_RDONLY), fd = open(out_file, O_WRONLY | O_TRUNC);
			if (nul >= 0) { dup2(nul, 0); if (nul > 2) close(nul); }
			if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
		}
		if (runner) execvp(runner, nav); else execv(nav[0], nav);
		if (cross) fprintf(stderr, "pomar: running a %s program needs %s: ", cross->name, runner);
		perror(runner ? runner : "exec"); _exit(127);
	}
	return pid;
#endif
}

/* ---- pomar test ---- */

/* the module prefixes (a path without .pmr or suffixes) under dir that have a _test file for this OS, in name order */
static void find_test_modules(const char *dir, StrList *out) {
	StrList names = {0};
	if (!dir_names(dir, &names)) { fprintf(stderr, "pomar: cannot open directory %s\n", dir); exit(1); }
	for (u32 i = 0; i < names.n; i++) {
		char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", dir, names.v[i]);
		struct stat st;
		if (stat(path, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) { if (!skip_walk_dir(names.v[i])) find_test_modules(path, out); continue; }
		size_t l = strlen(names.v[i]);
		if (!is_test_name(names.v[i])) continue;
		size_t bl = l - 9; const char *os = os_suffix(names.v[i], bl, &bl);   /* foo_linux_test.pmr is foo's */
		if (os && !os_matches(os)) continue;
		path[strlen(dir) + 1 + bl] = 0;
		int seen = 0;
		for (u32 k = 0; k < out->n; k++) seen |= !strcmp(out->v[k], path);
		if (!seen) list_push(out, path);
	}
}

/* Every module under dir with a file for this OS, as a prefix, in name order. Only check walks tests. */
static void find_modules(const char *dir, StrList *out, int include_tests) {
	StrList names = {0};
	if (!dir_names(dir, &names)) return;
	for (u32 i = 0; i < names.n; i++) {
		char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", dir, names.v[i]);
		struct stat st;
		if (stat(path, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) { if (!skip_walk_dir(names.v[i])) find_modules(path, out, include_tests); continue; }
		size_t l = strlen(names.v[i]);
		if (!is_pmr_name(names.v[i])) continue;
		size_t bl = l - 4;
		if (is_test_stem(names.v[i], bl)) {
			if (!include_tests) continue;
			bl -= 5;
		}
		const char *os = os_suffix(names.v[i], bl, &bl);
		if (os && !os_matches(os)) continue;
		path[strlen(dir) + 1 + bl] = 0;
		list_push(out, path);   /* x.pmr, x_linux.pmr and x_test.pmr all name x: load_module loads it once */
	}
}

static void find_check_modules(const char *dir, StrList *out) { find_modules(dir, out, 1); }
static void find_lib_modules(const char *dir, StrList *out) { find_modules(dir, out, 0); }

/* the running test, which the timer kills when it runs past --timeout */
static volatile sig_atomic_t test_timed_out;
#ifndef _WIN32
static volatile pid_t test_pid;
/* first SIGTERM, which a test binary answers by flushing its output; a second later SIGKILL */
static void test_alarm(int sig) {
	(void)sig;
	if (test_pid <= 0) return;
	if (test_timed_out) { kill(test_pid, SIGKILL); return; }
	test_timed_out = 1;
	kill(test_pid, SIGTERM);
	struct itimerval grace = {{0, 0}, {1, 0}};
	setitimer(ITIMER_REAL, &grace, NULL);
}
#endif
/* waits for the test; past the timeout it is killed and test_timed_out says so */
static void wait_test(Proc p, long timeout_ms, Ended *e) {
	test_timed_out = 0;
#ifdef _WIN32
	if (WaitForSingleObject(p, timeout_ms > 0 ? (DWORD)timeout_ms : INFINITE) == WAIT_TIMEOUT) { test_timed_out = 1; TerminateProcess(p, 1); }
	wait_proc(p, e);
#else
	test_pid = p;
	struct itimerval it = {{0, 0}, {timeout_ms / 1000, (timeout_ms % 1000) * 1000}};
	setitimer(ITIMER_REAL, &it, NULL);
	wait_proc(p, e);
	struct itimerval off = {{0, 0}, {0, 0}};
	setitimer(ITIMER_REAL, &off, NULL);
	test_pid = 0;
#endif
}

/* --timeout: 30s, 500ms, 2m, or bare seconds; 0 is no limit. -1 when it isn't one of those */
static long parse_duration_ms(const char *s) {
	char *end;
	double v = strtod(s, &end);
	if (end == s || v < 0) return -1;
	if (!*end || !strcmp(end, "s")) return (long)(v * 1000);
	if (!strcmp(end, "ms")) return (long)v;
	if (!strcmp(end, "m")) return (long)(v * 60000);
	return -1;
}

/* pomar test with several paths: each runs in a child, which sends "passed failed" here (a pipe; on Windows a file) instead of its summary */
static FILE *test_counts;

/* a test that ran: its id and how long it took */
typedef struct { char *id; double ms; int failed; } TestRun;
typedef VEC(TestRun) TestRuns;
static int slower_first(const void *a, const void *b) {
	const TestRun *x = a, *y = b;
	return x->ms > y->ms ? -1 : x->ms < y->ms ? 1 : strcmp(x->id, y->id);
}
/* --slowest: the count slowest tests, slowest first */
static void print_slowest(TestRuns *runs, u32 count) {
	if (!count || !runs->n) return;
	qsort(runs->v, runs->n, sizeof *runs->v, slower_first);
	int width = snprintf(NULL, 0, "%.1f", runs->v[0].ms);
	printf("slowest:\n");
	for (u32 i = 0; i < runs->n && i < count; i++) printf("  %*.1f ms  %s\n", width, runs->v[i].ms, runs->v[i].id);
}

/* the report's last lines, or for a parent its counts and, with --slowest, each test's time */
static int report_tests(u32 passed, u32 failed, TestRuns *runs, u32 slowest) {
	if (test_counts) {
		fflush(stdout);
		fprintf(test_counts, "%u %u\n", passed, failed);
		for (u32 i = 0; slowest && i < runs->n; i++) fprintf(test_counts, "%.3f %s\n", runs->v[i].ms, runs->v[i].id);
		fclose(test_counts); test_counts = NULL;
	} else {
		printf("%u passed, %u failed\n", passed, failed);
		print_slowest(runs, slowest);
	}
	return failed ? 1 : 0;
}

/* The tests that failed, kept for --failed in pomar's cache: a file per tested path, named by the hash of the path.
   Its first line is the path, then an id per line. Empty without a file, or with one that is not that */
static int failed_tests_file(const char *target, char *file, size_t cap) {
	char dir[PATH_MAX];
	cache_dir("failed-tests", dir, sizeof dir);
	return FITS(file, cap, "%s/%016llx", dir, (unsigned long long)fnv64(target, strlen(target), 1469598103934665603ull));
}
static void load_failed_tests(const char *target, StrList *ids) {
	char file[PATH_MAX];
	u32 len;
	char *text = failed_tests_file(target, file, sizeof file) ? read_file(file, &len) : NULL;
	if (!text) return;
	size_t head = strlen(target);
	if (!strncmp(text, target, head) && text[head] == '\n')
		for (char *line = text + head + 1, *nl; (nl = strchr(line, '\n')); line = nl + 1) { *nl = 0; if (*line) list_push(ids, line); }
	free(text);
}
static int has_id(char **ids, u32 n, const char *id) {
	for (u32 i = 0; i < n; i++) if (!strcmp(ids[i], id)) return 1;
	return 0;
}
/* After a run: what failed, and what failed before and did not run now but is still a test (all holds every id) */
static void save_failed_tests(const char *target, const TestRuns *runs, char **all, u32 nall) {
	StrList old = {0};
	Text text = {0};
	u32 count = 0;
	load_failed_tests(target, &old);
	text_add(&text, "%s\n", target);
	for (u32 i = 0; i < old.n; i++) {
		int ran = 0;
		for (u32 k = 0; k < runs->n && !ran; k++) ran = !strcmp(runs->v[k].id, old.v[i]);
		if (!ran && has_id(all, nall, old.v[i])) { text_add(&text, "%s\n", old.v[i]); count++; }
	}
	for (u32 k = 0; k < runs->n; k++) if (runs->v[k].failed) { text_add(&text, "%s\n", runs->v[k].id); count++; }
	char file[PATH_MAX], tmp[PATH_MAX + 32];
	if (failed_tests_file(target, file, sizeof file)) {
		if (!count) remove(file);
		else {
			snprintf(tmp, sizeof tmp, "%s.%d.tmp", file, pmr_pid());
			if (write_all(tmp, text.s, text.n) || pmr_replace_file(tmp, file)) {
				remove(tmp);
				fprintf(stderr, "pomar: cannot write %s: --failed will not know this run\n", file);
			}
		}
	}
	free(text.s);
}

/* Runs each test in a process of its own, output captured, into runs. Go-style report; 0, or 1 when a test could not start */
static int run_tests(const char *exe, int wasm, const Target *cross, char **ids, char **names, u32 n, int verbose, long timeout_ms, TestRuns *runs) {
#ifndef _WIN32
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_handler = test_alarm; sa.sa_flags = SA_RESTART;
	sigaction(SIGALRM, &sa, NULL);
#endif
	for (u32 t = 0; t < n; t++) {
		/* the test's output, read back once it has ended */
		char tmpl[PATH_MAX];
#ifdef _WIN32
		if (!FITS(tmpl, sizeof tmpl, "%s/pomar-testout-%d-%u", tmp_dir(), (int)getpid(), t)) return too_long(tmp_dir());
#else
		if (!FITS(tmpl, sizeof tmpl, "%s/pomar-testout-XXXXXX", tmp_dir())) return too_long(tmp_dir());
		int fd = mkstemp(tmpl);
		if (fd < 0) { perror("pomar: mkstemp"); return 1; }
		close(fd);
#endif
		char *av[3] = {(char *)exe, ids[t], NULL};
		printf("run   %s\n", names[t]);
		fflush(stdout);
		double t0 = now_ms();
		Proc pid = spawn_program(av, wasm, cross, tmpl);
		if (pid == NO_PROC) { remove(tmpl); return 1; }
		Ended status;
		wait_test(pid, timeout_ms, &status);
		double ms = now_ms() - t0;
		u32 len; char *out = read_file(tmpl, &len);
		if (!out) out = xcalloc(1);
		remove(tmpl);
		int ok = ended_ok(&status);
		TestRun run = {ids[t], ms, !ok};
		vpush(*runs, run);
		if (ok) printf("ok    %s\n", names[t]);
		else if (test_timed_out) {
			if (timeout_ms % 1000) printf("FAIL  %s  (timeout %ldms)\n", names[t], timeout_ms);
			else printf("FAIL  %s  (timeout %lds)\n", names[t], timeout_ms / 1000);
		}
		else printf("FAIL  %s  (%.2fs)\n", names[t], ms / 1000.0);
		if (!ok || verbose) {
			for (char *line = out; *line;) {
				char *nl = strchr(line, '\n');
				printf("    %.*s\n", (int)(nl ? nl - line : (long)strlen(line)), line);
				if (!nl) break;
				line = nl + 1;
			}
		}
		if (!ok && test_timed_out) {}
#ifdef _WIN32
		else if (!ok && !status.exited) printf("    crashed (status 0x%08x)\n", (unsigned)status.sig);
#else
		else if (!ok && status.sig) printf("    killed by signal %d\n", status.sig);
#endif
		else if (!ok && status.code != 101) printf("    exit status %d\n", status.code);   /* 101 is a panic, which printed itself */
		free(out);
	}
	return 0;
}

/* ---- phase timings ---- */

#ifdef _WIN32
static double now_ms(void) {
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
#else
static double now_ms(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0; }
#endif

/* the phase timings: a phase names itself when it starts, and gets its time when it ends, so a
   long build shows where it is. An error printed meanwhile takes the line (phase_break); the time
   then comes on a line of its own */
static int timing = -1;
static const char *phase_name;
static double phase_t0;
static void phase_begin(const char *name) {
	phase_name = name; phase_t0 = now_ms();
	ZONE(name, NULL);
	if (!timing) return;
	fprintf(stderr, "pomar: %s", name);
	phase_open = 1;
}
static void phase_end(const char *tail) {
	double ms = now_ms() - phase_t0;
	ZONE_END();
	diag_flush();
	if (!timing) return;
	if (!phase_open) fprintf(stderr, "pomar: %s", phase_name);
	fprintf(stderr, " %.1f ms%s\n", ms, tail);
	phase_open = 0;
}

/* the sizes --time-trace sets the times against */
static void zone_counts_front(void) {
	if (!zones_on) return;   /* total_lines reads every byte of the source */
	zone_count("lines", total_lines()); zone_count("modules", mods.n); zone_count("tokens", toks.n);
	zone_count("nodes", nodes.n); zone_count("declarations", decls.n); zone_count("types", types.n);
}

/* ---- the front end ---- */

/* the front end: load the program, order its modules, check it; 0, or 1 after errors */
static int no_tests_found;   /* the module has no _test.pmr: a test run reports it as skipped, not as broken */
static int front_end(const char *file, const char *root_dir, StrList *test_mods, int is_testcmd, int wasm_ffi) {
	phase_begin("parse");
	if (load_root(file)) return 1;
	/* pomar test: the first one is the root; pomar check dir: the root is the main file, wherever it sorts */
	for (u32 i = is_testcmd ? 1 : 0; i < test_mods->n; i++) load_module(test_mods->v[i], NULL, NONE, NONE);
	load_program(root_dir);
	phase_end("");
	if (n_errors > n_repaired) return 1;   /* a repaired parse error still lets the checker report the rest */
	if (is_testcmd) {
		int any = 0;
		for (u32 m = 0; m < mods.n; m++) any |= mods.v[m].tests_run;
		if (!any) { load_fail("no _test.pmr file for %s", file); no_tests_found = 1; return 1; }
	}
	ZONE("order modules", NULL);
	int cyclic = load_order();
	ZONE_END();
	if (cyclic) return 1;
	phase_begin("check");
	check_program();
	if (wasm_ffi && !n_errors) check_wasm_ffi();
	phase_end("");
	return n_errors != 0;
}

/* ---- pomar check --fix ---- */

/* The edits of a check go into the files' text in memory (overlays), and the program is checked again, until no edit
   is left: an edit inside another one waits for the next round. Only text that passed a whole check is written. */
typedef struct { char *path, *real, *text; u32 len, fixes; int refused; } FixFile;   /* real: links resolved; text: the file as it was read */
static VEC(FixFile) fix_files;
#define FIX_ROUNDS 16

/* NULL when the module's file is fixed already through another path: two imports of one file, one of them by a link */
static FixFile *fix_file_of(const Module *m) {
	char real[PATH_MAX];
	if (!real_path(m->path, real)) snprintf(real, sizeof real, "%s", m->path);
	for (u32 i = 0; i < fix_files.n; i++)
		if (!strcmp(fix_files.v[i].real, real)) return strcmp(fix_files.v[i].path, m->path) ? NULL : &fix_files.v[i];
	FixFile f = {xstrdup(m->path), xstrdup(real), xrealloc(NULL, (size_t)m->src_len + 1), m->src_len, 0, 0};
	memcpy(f.text, m->src, (size_t)m->src_len + 1);
	vpush(fix_files, f);
	return &fix_files.v[fix_files.n - 1];
}
/* path is root or inside it, links resolved */
static int path_inside(const char *path, const char *root) {
	char p[PATH_MAX], r[PATH_MAX];
	if (!real_path(path, p) || !real_path(root, r)) return 0;
	size_t n = strlen(r);
	while (n && r[n - 1] == '/') n--;
	return !strncmp(p, r, n) && (!p[n] || p[n] == '/');
}
static int fix_order(const void *a, const void *b) {
	const LintFix *x = a, *y = b;
	if (x->mod != y->mod) return x->mod < y->mod ? -1 : 1;
	if (x->start != y->start) return x->start < y->start ? -1 : 1;
	return x->end < y->end ? -1 : x->end > y->end;
}
/* one silent check of the program; its diagnostics are in diags, its edits in lint_fixes. Whether it has errors */
static int fix_check(const char *file, const char *root_dir, StrList *mods_named) {
	jmp_buf stop;
	diag_bail = &stop;   /* too many errors */
	int bad = setjmp(stop) ? 1 : front_end(file, root_dir, mods_named, 0, 0);
	diag_bail = NULL;
	errors_quiet = 0; err_peeking = 0; err_site = NONE; error_hook = NULL;
	return bad || n_errors;
}
static void fix_reset(void) { check_reset(); types_reset(); parse_reset(); lex_reset(); load_reset(); diag_reset(); }
/* puts this check's edits into the overlays, or with write 0 only counts them; how many. Only files under root: another
   project's are not ours to change */
static u32 fix_apply(const char *root, int write) {
	int in_std = path_inside(root, std_dir);
	u32 applied = 0;
	if (lint_fixes.n) qsort(lint_fixes.v, lint_fixes.n, sizeof *lint_fixes.v, fix_order);
	for (u32 i = 0, next; i < lint_fixes.n; i = next) {
		const Module *m = &mods.v[lint_fixes.v[i].mod];
		for (next = i; next < lint_fixes.n && lint_fixes.v[next].mod == lint_fixes.v[i].mod; next++) {}
		if ((m->is_std && !in_std) || !path_inside(m->path, root)) continue;
		FixFile *f = fix_file_of(m);
		if (!f || f->refused) continue;
		Text out = {0};
		u32 at = 0;
		for (u32 k = i; k < next; k++) {
			const LintFix *e = &lint_fixes.v[k];
			if (e->start < at || e->end < e->start || e->end > m->src_len) continue;
			text_add_bytes(&out, m->src + at, e->start - at);
			text_add_bytes(&out, e->text, strlen(e->text));
			at = e->end;
			f->fixes += write; applied++;
		}
		text_add_bytes(&out, m->src + at, m->src_len - at);
		if (write) load_overlay(m->path, out.s, (u32)out.n);
		free(out.s);
	}
	return applied;
}
/* the edits made errors: the files they are in stay as they were, or all do when the errors are elsewhere */
static void fix_refuse(void) {
	int any = 0;
	for (int all = 0; all < 2 && !any; all++) for (u32 i = 0; i < fix_files.n; i++) {
		FixFile *f = &fix_files.v[i];
		const Diag *why = NULL;
		if (f->refused || !f->fixes) continue;
		for (u32 k = 0; k < diags.n && !why; k++)
			if (diags.v[k].kind == DIAG_ERROR && (all || (diags.v[k].file != NONE && !strcmp(mods.v[diags.v[k].file].path, f->path)))) why = &diags.v[k];
		if (!why && !all) continue;
		any = f->refused = 1;
		load_overlay_drop(f->path);
		fprintf(stderr, "pomar: --fix leaves %s as it is, its fixes do not check:\n", f->path);
		if (why) { diag_print(why); diag_flush(); }
	}
}
/* writes text over the file, through a temporary file beside it; 0, or 1 after printing why not */
static int fix_write(const FixFile *f, const char *text, u32 len) {
	char real[PATH_MAX], tmp[PATH_MAX + 32];
	struct stat st;
	u32 now_len;
	char *now = read_file(f->path, &now_len);
	int same = now && now_len == f->len && !memcmp(now, f->text, now_len);
	free(now);
	if (!same) { fprintf(stderr, "pomar: --fix leaves %s as it is: the file changed meanwhile\n", f->path); return 1; }
	/* the file a link names is written, and keeps its permissions */
	int ok = real_path(f->path, real) && !stat(real, &st) && !access(real, 2) && FITS(tmp, sizeof tmp, "%s.%d.fix-tmp", real, pmr_pid());
	if (ok) {
		ok = !write_all(tmp, text, len);
#ifndef _WIN32
		ok = ok && !chmod(tmp, st.st_mode & 07777);
#endif
		ok = ok && !pmr_replace_file(tmp, real);
		if (!ok) remove(tmp);
	}
	if (!ok) fprintf(stderr, "pomar: --fix cannot write %s\n", f->path);
	return !ok;
}
/* a file in pomar fmt's form is given back in it: an edit moves the columns fmt lines up. NULL when it was not */
static char *fix_formatted(const FixFile *f, const char *text, u32 len, u32 *res_len) {
	char *was, *now;
	u32 was_len;
	if (fmt_text(f->text, f->len, &was, &was_len)) return NULL;
	int clean = was_len == f->len && !memcmp(was, f->text, was_len);
	free(was);
	return clean && !fmt_text(text, len, &now, res_len) ? now : NULL;
}
/* pomar check --fix: fixes the files under root, then leaves the compiler as new for the check that reports what
   remains. 0, or 1 when a file could not be fixed */
static int fix_sources(const char *file, const char *root_dir, StrList *mods_named, const char *root) {
	int save_timing = timing, failed = 0, broken = 0;
	timing = 0; diag_collect = 1; lint_fix_mode = 1;
	for (int round = 0;; round++) {
		if (round) fix_reset();
		if (fix_check(file, root_dir, mods_named)) {
			u32 edited = 0;
			for (u32 i = 0; i < fix_files.n; i++) edited += fix_files.v[i].fixes && !fix_files.v[i].refused;
			if (!edited) { broken = 1; break; }
			fix_refuse();
			failed = 1;
			continue;
		}
		/* the text of the last round is checked like every other, and stays as it is */
		if (!fix_apply(root, round < FIX_ROUNDS)) break;
		if (round >= FIX_ROUNDS) {
			fprintf(stderr, "pomar check --fix: stopped after %d rounds; run again for the remaining fixes\n", FIX_ROUNDS);
			break;
		}
	}
	fix_reset();
	timing = save_timing; diag_collect = 0; lint_fix_mode = 0;
	u32 fixes = 0, files = 0;
	for (u32 i = 0; i < fix_files.n; i++) {
		FixFile *f = &fix_files.v[i];
		u32 len, res_len;
		const char *text = load_overlay_text(f->path, &len);
		if (!text) continue;
		char *mine = xrealloc(NULL, (size_t)len + 1), *res = NULL;
		memcpy(mine, text, (size_t)len + 1);
		load_overlay_drop(f->path);
		if (broken || f->refused) { free(mine); continue; }
		res = fix_formatted(f, mine, len, &res_len);
		if (fix_write(f, res ? res : mine, res ? res_len : len)) failed = 1;
		else {
			printf("fixed %s: %u fix%s\n", f->path, f->fixes, f->fixes == 1 ? "" : "es");
			fixes += f->fixes; files++;
		}
		free(res); free(mine);
	}
	if (broken) fprintf(stderr, "pomar: --fix changes no file while there are errors\n");
	else printf("%u fix%s in %u file%s\n", fixes, fixes == 1 ? "" : "es", files, files == 1 ? "" : "s");
	fflush(stdout);
	return failed;
}

/* ---- pomar check --watch ---- */

/* pomar check --watch: each run is a forked child doing a plain pomar check. The child sends the
   files it loaded down a pipe ("!n" ends with its error count); the parent stats them and their folders */
static FILE *watch_out;
static void watch_send(void) {
	if (!watch_out) return;
	for (u32 m = 0; m < mods.n; m++) fprintf(watch_out, "%s\n", mods.v[m].path);
	fprintf(watch_out, "!%d\n", n_errors);
	fclose(watch_out); watch_out = NULL;
}
static u64 watch_print(StrList *paths) {
	u64 h = 1469598103934665603ull;
	for (u32 i = 0; i < paths->n; i++) {
		struct stat st;
		u64 x[5] = {0};
		if (stat(paths->v[i], &st) == 0 && S_ISDIR(st.st_mode)) {
			/* a folder counts by its .pmr names only: other files come and go, in /tmp all the time */
			DIR *d = opendir(paths->v[i]);
			struct dirent *e;
			x[0] = 2;
			while (d && (e = readdir(d))) {
				if (!ends_with(e->d_name, ".pmr")) continue;
				u64 eh = 1469598103934665603ull;
				for (const char *c = e->d_name; *c; c++) { eh ^= (u8)*c; eh *= 1099511628211ull; }
				x[1] += eh;   /* a sum: readdir's order does not matter */
			}
			if (d) closedir(d);
		} else if (stat(paths->v[i], &st) == 0) {
#if defined(__APPLE__)
			long ns = st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
			long ns = 0;
#else
			long ns = st.st_mtim.tv_nsec;
#endif
			x[0] = 1; x[1] = (u64)st.st_mtime; x[2] = (u64)ns; x[3] = (u64)st.st_size; x[4] = (u64)st.st_ino;
		}
		for (int k = 0; k < 5; k++) { h ^= x[k]; h *= 1099511628211ull; }
	}
	return h;
}
static void watch_add(StrList *l, const char *p) {
	for (u32 i = 0; i < l->n; i++) if (!strcmp(l->v[i], p)) return;
	list_push(l, p);
}
static void watch_add_dir(StrList *l, const char *file) { char *dir = dir_of(file); watch_add(l, dir); free(dir); }
static void watch_quit(int sig) { (void)sig; _exit(0); }
#ifdef _WIN32
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
static void sleep_ms(int ms) { struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000}; nanosleep(&t, NULL); }
#endif
/* the child's list of files; without one (it exited early) errs stays -1 and the last list stays */
static void watch_read(FILE *f, StrList *got, int *errs) {
	char line[PATH_MAX + 2];
	while (f && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (line[0] == '!') *errs = atoi(line + 1); else watch_add(got, line);
	}
	if (f) fclose(f);
}
#ifdef _WIN32
static char exe_path[4096];
#endif
/* one check. On Unix a forked child does it, and this returns true in the child, which goes on to
   check; on Windows pomar runs itself again without --watch, the list coming back through a file */
static int watch_run(int argc, char **argv, StrList *got, int *errs, Ended *st) {
#ifdef _WIN32
	char list[PATH_MAX]; snprintf(list, sizeof list, "%s/pomar-watch-%d", tmp_dir(), (int)getpid());
	SetEnvironmentVariableA("POMAR_WATCH_OUT", list);
	char **av = xcalloc(sizeof(char *) * (size_t)(argc + 1)); int j = 0;
	av[j++] = exe_path;
	for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--watch")) av[j++] = argv[i];
	char *line = win_cmdline(av);
	Proc p = win_spawn(line, NULL);
	free(line); free(av);
	if (p == NO_PROC) { fprintf(stderr, "pomar: cannot start %s\n", exe_path); exit(1); }
	wait_proc(p, st);
	watch_read(fopen(list, "r"), got, errs);
	remove(list);
	return 0;
#else
	(void)argc; (void)argv;
	int fds[2];
	if (pipe(fds)) { perror("pomar: pipe"); exit(1); }
	pid_t pid = fork();
	if (pid < 0) { perror("pomar: fork"); exit(1); }
	if (pid == 0) { signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL); close(fds[0]); watch_out = fdopen(fds[1], "w"); return 1; }
	close(fds[1]);
	watch_read(fdopen(fds[0], "r"), got, errs);
	wait_proc(pid, st);
	return 0;
#endif
}
/* returns only in a child, which goes on to check */
static void watch_loop(const char *target, int argc, char **argv) {
	int tty = isatty(2);
	StrList paths = {0};
	u32 nfiles = 0;
	signal(SIGINT, watch_quit); signal(SIGTERM, watch_quit);
	for (int run = 0;; run++) {
		if (tty) fprintf(stderr, "\033[H\033[2J\033[3J");
		else if (run) fprintf(stderr, "----\n");
		StrList got = {0};
		int errs = -1;
		Ended st;
		if (watch_run(argc, argv, &got, &errs, &st)) return;
		if (errs >= 0) {
			for (u32 i = 0; i < paths.n; i++) free(paths.v[i]);
			paths.n = 0; nfiles = got.n;
			for (u32 i = 0; i < got.n; i++) { watch_add(&paths, got.v[i]); watch_add_dir(&paths, got.v[i]); }
		}
		for (u32 i = 0; i < got.n; i++) free(got.v[i]);
		free(got.v);
		/* a file target's folder catches a save by rename; a folder target is watched itself */
		struct stat ts;
		watch_add(&paths, target);
		if (stat(target, &ts) || !S_ISDIR(ts.st_mode)) watch_add_dir(&paths, target);
		time_t now = time(NULL); char hms[16]; strftime(hms, sizeof hms, "%H:%M:%S", localtime(&now));
		if (!st.exited) fprintf(stderr, "pomar: check crashed (%d) · %s\n", st.sig, hms);
		else if (st.code == 0) fprintf(stderr, "pomar: ok · %s · %u files watched\n", hms, nfiles);
		else if (errs > 0) fprintf(stderr, "pomar: %d error%s · %s\n", errs, errs == 1 ? "" : "s", hms);
		else fprintf(stderr, "pomar: failed · %s\n", hms);
		/* wait for a change, then until nothing moved for 150 ms: editors save by temp file and rename */
		u64 h0 = watch_print(&paths), h;
		while ((h = watch_print(&paths)) == h0) sleep_ms(200);
		for (;;) { sleep_ms(150); u64 h2 = watch_print(&paths); if (h2 == h) break; h = h2; }
	}
}

/* ---- the command line ---- */

#ifndef POMAR_VERSION
#define POMAR_VERSION "dev"
#endif

/* pomar doctor: what this install has, what it lacks and how to get it, then a real build of hello */
static int doctor_main(const char *self) {
	int bad = 0;
	char p[PATH_MAX];
	printf("pomar %s in %s\n\n", POMAR_VERSION, exe_dir);
	const char *files[] = { "std", "vendor", "rt/rt.c", "rt.o" };
	for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
		if (i == 3) snprintf(p, sizeof p, "%s/rt.o", exe_dir);
		else if (i < 2) snprintf(p, sizeof p, "%s", i == 0 ? std_dir : vendor_dir);
		else snprintf(p, sizeof p, "%s/../%s", exe_dir, files[i]);
		int ok = access(p, 0) == 0;
		if (!ok) bad = 1;
		printf("  %-8s %-10s %s\n", ok ? "ok" : "MISSING", files[i], p);
	}
#ifdef _WIN32
	snprintf(p, sizeof p, "%s/pomar-lsp.exe", exe_dir);
#else
	snprintf(p, sizeof p, "%s/pomar-lsp", exe_dir);
#endif
	if (access(p, 0) == 0) printf("  %-8s %-10s %s\n", "ok", "pomar-lsp", p);
	else printf("  %-8s %-10s %s\n  %-8s %-10s install: make lsp, or take bin/pomar-lsp from the release archive\n", "-", "pomar-lsp", "the language server for editors, optional", "", "");
	printf("\n");
#ifdef _WIN32
	/* vsenv.bat is in the install's root, not in bin: with only bin on PATH its bare name does not run */
	char cl_install[PATH_MAX + 128] = "Visual Studio Build Tools; run from a Developer Prompt";
	char vsenv[PATH_MAX];
	snprintf(p, sizeof p, "%s/../vsenv.bat", exe_dir);
	if (real_path(p, vsenv)) {
		for (char *c = vsenv; *c; c++) if (*c == '/') *c = '\\';
		snprintf(cl_install, sizeof cl_install, "Visual Studio Build Tools; then run %s in this prompt, or use a Developer Prompt",
			strchr(vsenv, ' ') ? xfmt("\"%s\"", vsenv) : vsenv);
	}
#endif
	struct { const char *name, *what, *install; int required; } tools[] = {
#ifdef _WIN32
		{ "cl", "C compiler and linker", cl_install, 1 },
#elif defined(__APPLE__)
		{ "cc", "C compiler and linker", "xcode-select --install", 1 },
#else
		{ "cc", "C compiler and linker", "sudo apt install build-essential   (Fedora: sudo dnf install gcc)", 1 },
		{ "mold", "fast linker, optional", "sudo apt install mold", 0 },
#endif
		{ "zig", "cross builds (--target), optional", "https://ziglang.org/download/", 0 },
		{ "node", "running --target wasm, optional", "https://nodejs.org/", 0 },
	};
	const char *cc_env = getenv("CC");
	for (size_t i = 0; i < sizeof tools / sizeof *tools; i++) {
		const char *name = i == 0 && cc_env && *cc_env ? cc_env : tools[i].name;
		/* CC may be a command prefix such as "zig cc", as toolchain() takes it: its first word is the program */
		char first[PATH_MAX]; struct stat st;
		if (stat(name, &st) == 0) snprintf(first, sizeof first, "%s", name);
		else snprintf(first, sizeof first, "%.*s", (int)strcspn(name, " \t"), name);
		int ok = find_on_path(first, p, sizeof p);
		if (!ok && tools[i].required) bad = 1;
		printf("  %-8s %-10s %s\n", ok ? "ok" : tools[i].required ? "MISSING" : "-", name, ok ? p : tools[i].what);
		if (!ok) printf("  %-8s %-10s install: %s\n", "", "", tools[i].install);
	}
	/* the lookup --target wasm does: clang or zig, wasm-ld on PATH, Homebrew's keg-only lld or POMAR_WASM_LD */
	if (find_wasm_tools(1)) printf("  %-8s %-10s %s, %s\n", "ok", "wasm", wasm_cc, wasm_ld);
	else printf("  %-8s %-10s %s\n  %-8s %-10s install: %s\n", "-", "wasm", "--target wasm and web, optional", "", "",
		"sudo apt install clang lld   (macOS: brew install lld), or zig");
	if (bad) { printf("\nfix the MISSING lines above, then run pomar doctor again\n"); return 1; }
	/* a real build, link and run: the one check that proves the runtime links here */
	char dir[PATH_MAX], src[PATH_MAX + 16];
	if (!FITS(dir, sizeof dir, "%s/pomar-doctor-%d", tmp_dir(), (int)getpid())) return too_long(tmp_dir());
	if (mkdir(dir, 0755) != 0) {
		printf("\ncannot create %s: %s\n", dir, strerror(errno));
		return 1;
	}
	snprintf(src, sizeof src, "%s/hello.pmr", dir);
	FILE *f = fopen(src, "w");
	if (!f) {
		printf("\ncannot write %s\n", src);
#ifdef _WIN32
		_rmdir(dir);
#else
		rmdir(dir);
#endif
		return 1;
	}
	int wrote = fputs("fn main() { println(\"hello from pomar\") }\n", f) >= 0;
	if (fclose(f) != 0 || !wrote) {
		printf("\ncannot write %s\n", src);
		remove(src);
#ifdef _WIN32
		_rmdir(dir);
#else
		rmdir(dir);
#endif
		return 1;
	}
	(void)self;
	printf("\n  building and running %s\n", src);
	fflush(stdout);
	int rc = run_command(xfmt("%s run %s --quiet", quoted("%s/pomar", exe_dir), quoted("%s", src)));
	remove(src);
#ifdef _WIN32
	_rmdir(dir);   /* the C runtime's remove takes files only there */
#else
	rmdir(dir);
#endif
	printf(rc == 0 ? "\nall good\n" : "\nthe hello build failed: the lines above say why\n");
	return rc == 0 ? 0 : 1;
}

/* asked: --help, to stdout with success; else the command line was wrong */
static void usage(int asked) {
	fprintf(asked ? stdout : stderr,
		"usage: pomar version | pomar --version | pomar doctor   (the version; what this install has and lacks, then a hello build)\n"
		"usage: pomar build file.pmr|dir [-o out] [--release] [--unchecked] [--stack-trace|--no-stack-trace] [--memtrace] [--cc[=compiler]] [--emit-c] [--target name] [--shared|--archive] [--preload path] [--flag name] [--time|--quiet]\n"
		"         --release      tinygen's C through the C compiler at -O2, as one program (LTO) on Linux\n"
		"         --unchecked    integer + - * wrap and u8(x) truncates instead of panicking\n"
		"         --stack-trace  panics print the call chain (the default in debug builds; free until a panic on native, a few instructions per call on wasm)\n"
		"         --no-stack-trace  no call chain (the default with --release)\n"
		"         --memtrace     record every allocation, free and reset with its call chain into a log (POMAR_MEMTRACE=path; see doc/spec/memory.md)\n"
		"         --cc[=name]    tinygen's C through a C compiler instead of tinygen's own object (CC, or cc)\n"
		"         --emit-c       also keep the generated C file next to the output\n"
		"         -j n           threads and C compiler jobs at once (default: by program size and CPUs)\n"
		"         --time         print how long each compile phase took (the default on a terminal); --quiet: not\n"
		"         --time-trace f where the compile time goes, written to f as a Chrome trace: open it in ui.perfetto.dev or speedscope\n"
		"         --target name  wasm (clang and wasm-ld or zig, runs under node), web, or linux-x64, linux-arm64, macos-x64, macos-arm64,\n"
		"                        windows-x64: built and linked by zig cc when it is not this machine; android-arm64, android-x64:\n"
		"                        by the NDK's clang, run on the device adb reaches\n"
		"         --target web   -o names a folder: name.wasm, pomar.js, index.html (default name-web)\n"
		"         --shared       a shared library with #export symbols and optional pomar_main (libname.so on Linux/Android, libname.dylib on macOS)\n"
		"         --archive      a static library archive with #export symbols for C or cgo (libname.a, name.lib with MSVC)\n"
		"         --preload p    with --target web: the page fetches file or folder p before main, for std/os\n"
		"         --flag name    build::flag(\"name\") is true (std/build); repeatable\n"
		"         --deny-warnings  a warning fails the command, as an error does (also for run, test and check)\n"
		"       pomar run file.pmr [-- args...]\n"
		"       pomar test [dir|file.pmr ...] [--run substr] [--failed] [--slowest n] [-v] [--list] [--timeout 10s] [build flags]   run the test_ fns of the _test files (default: .)\n"
		"         several paths  each is built and run on its own; one summary at the end\n"
		"         --timeout d    a test running longer is killed and fails (default 10s; ms, s or m; 0 is no limit)\n"
		"         --failed       only the tests that failed when this path was last tested\n"
		"         --slowest n    after the summary, the n tests that took longest\n"
		"       pomar check file.pmr|dir [--os linux|android|macos|windows|wasm] [--watch] [--fix]\n"
		"         dir            the whole project in one pass: every file with fn main, every module under it, the _test files\n"
		"         --os name      the files of another OS\n"
		"         --watch        check again whenever a loaded file or its folder changes; Ctrl-C ends it\n"
		"         --fix          rewrite what a warning has one safe answer for, in the files of dir or beside file.pmr; then check\n"
		"       pomar fmt [--check] [file.pmr|dir ...]   format in place (default: .); --stdin formats standard input\n"
		"       pomar api module|dir [name | --takes Type] [--all] [--os name]   the pub declarations, signatures and doc summaries; with name, its whole doc, and for a type its functions\n"
		"       pomar audit [file.pmr|dir] [--os name] [--json] [--include-std]   the trust boundaries: extern, #library and #c_source, #unsafe, #alloc, std's C heap calls (default: .)\n");
	exit(asked ? 0 : 2);
}
static int is_help(const char *arg) { return !strcmp(arg, "--help") || !strcmp(arg, "-h"); }

/* What the command line asked for. */
typedef struct {
	const char *cmd;            /* build, run, test or check */
	int is_run, is_check, is_test;
	const char *file;           /* the file or directory named first; then the program's main file */
	const char *out;            /* -o */
	int emit_c, wasm, web, release, unchecked, memtrace, jobs, shared, archive;
	int use_cc, cc_given;       /* --cc; --cc=name, which a --target build uses too, instead of zig cc */
	const char *cc_name;        /* CC, or --cc=name */
	int trace;                  /* --stack-trace 1, --no-stack-trace 0, neither -1 */
	const Target *tgt;          /* --target, NULL for none and for wasm and web */
	const char *os_flag, *run_filter, *time_trace;
	int verbose, list_only, watch, deny_warnings, quiet, fix;
	int failed_only;            /* --failed */
	u32 slowest;                /* --slowest n, 0 without it */
	long timeout_ms;            /* -2: not given */
	char **preloads; int npre;
	char **test_paths; int ntest_paths;
	char *is_test_path;         /* by argv index: a child of pomar test gets the rest of the arguments */
	int run_args;               /* the argv index of the program's own arguments, after -- */
} Options;

/* reads the command line into opt; 0, or the exit code after an error */
static int parse_options(int argc, char **argv, Options *opt) {
	memset(opt, 0, sizeof *opt);
	opt->cmd = argv[1];
	opt->file = argv[2];
	opt->run_args = argc;
	opt->trace = -1;
	opt->timeout_ms = -2;
	opt->cc_name = getenv("CC");
	opt->preloads = xcalloc(sizeof(char *) * (size_t)argc);
	opt->test_paths = xcalloc(sizeof(char *) * (size_t)argc);
	opt->is_test_path = xcalloc((size_t)argc);
	opt->test_paths[opt->ntest_paths++] = (char *)opt->file;
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) opt->out = argv[++i];
		else if (!strcmp(argv[i], "--emit-c")) opt->emit_c = 1;
		else if (!strcmp(argv[i], "--shared")) opt->shared = 1;
		else if (!strcmp(argv[i], "--archive")) opt->archive = 1;
		else if (!strcmp(argv[i], "--time")) timing = 1;
		else if (!strcmp(argv[i], "--time-trace") && i + 1 < argc) opt->time_trace = argv[++i];
		else if (!strcmp(argv[i], "--quiet")) timing = 0, opt->quiet = 1;
		else if (!strcmp(argv[i], "--release")) opt->release = 1;
		else if (!strcmp(argv[i], "--unchecked")) opt->unchecked = 1;
		else if (!strcmp(argv[i], "--stack-trace")) opt->trace = 1;
		else if (!strcmp(argv[i], "--no-stack-trace")) opt->trace = 0;
		else if (!strcmp(argv[i], "--memtrace")) opt->memtrace = 1;
		else if (!strcmp(argv[i], "-j") && i + 1 < argc) opt->jobs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cc")) opt->use_cc = 1;
		else if (!strncmp(argv[i], "--cc=", 5)) { opt->use_cc = 1; opt->cc_name = argv[i] + 5; opt->cc_given = 1; }
		else if (!strcmp(argv[i], "--target") && i + 1 < argc) {
			const char *t = argv[++i];
			size_t k = 0, nt = sizeof targets / sizeof targets[0];
			if (!strcmp(t, "wasm")) { opt->wasm = 1; continue; }
			if (!strcmp(t, "web")) { opt->wasm = opt->web = 1; continue; }
			while (k < nt && strcmp(targets[k].name, t)) k++;
			if (k == nt) {
				fprintf(stderr, "pomar: unknown target %s; the targets are wasm, web", t);
				for (k = 0; k < nt; k++) fprintf(stderr, ", %s", targets[k].name);
				fprintf(stderr, "\n");
				return 2;
			}
			opt->tgt = &targets[k];
		}
		else if (!strcmp(argv[i], "--preload") && i + 1 < argc) opt->preloads[opt->npre++] = argv[++i];
		else if (!strcmp(argv[i], "--flag") && i + 1 < argc) {
			build_flags = xrealloc(build_flags, sizeof(char *) * (n_build_flags + 1));
			build_flags[n_build_flags++] = argv[++i];
		}
		else if (!strcmp(argv[i], "--os") && i + 1 < argc) opt->os_flag = argv[++i];
		else if (!strcmp(argv[i], "--run") && i + 1 < argc) opt->run_filter = argv[++i];
		else if (!strcmp(argv[i], "-v")) opt->verbose = 1;
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
			opt->timeout_ms = parse_duration_ms(argv[++i]);
			if (opt->timeout_ms < 0) { fprintf(stderr, "pomar: --timeout takes a duration like 30s, 500ms or 2m\n"); return 2; }
		}
		else if (!strcmp(argv[i], "--list")) opt->list_only = 1;
		else if (!strcmp(argv[i], "--watch")) opt->watch = 1;
		else if (!strcmp(argv[i], "--fix")) opt->fix = 1;
		else if (!strcmp(argv[i], "--failed")) opt->failed_only = 1;
		else if (!strcmp(argv[i], "--slowest") && i + 1 < argc) {
			const char *count = argv[++i];
			long n = strspn(count, "0123456789") == strlen(count) ? strtol(count, NULL, 10) : 0;
			if (n <= 0) { fprintf(stderr, "pomar: --slowest takes how many tests to show, 1 or more\n"); return 2; }
			opt->slowest = n > INT_MAX ? INT_MAX : (u32)n;
		}
		else if (!strcmp(argv[i], "--deny-warnings")) opt->deny_warnings = 1;
		else if (!strcmp(argv[i], "--")) { opt->run_args = i + 1; break; }
		else if (!strcmp(opt->cmd, "test") && argv[i][0] != '-') { opt->test_paths[opt->ntest_paths++] = argv[i]; opt->is_test_path[i] = 1; }
		else if (is_help(argv[i])) usage(1);
		else usage(0);
	}
#ifdef _WIN32
	for (int i = 2; i < opt->run_args; i++) if (argv[i][0] != '-') slashes(argv[i]);   /* paths as cmd.exe spells them */
#endif
	opt->is_run = !strcmp(opt->cmd, "run"); opt->is_check = !strcmp(opt->cmd, "check"); opt->is_test = !strcmp(opt->cmd, "test");
	if (!opt->is_run && !opt->is_check && !opt->is_test && strcmp(opt->cmd, "build")) usage(0);
	if (!opt->is_test && opt->file[0] == '-') usage(0);
	if (opt->watch && !opt->is_check) { fprintf(stderr, "pomar: --watch is for pomar check\n"); return 2; }
	if (opt->fix && !opt->is_check) { fprintf(stderr, "pomar: --fix is for pomar check\n"); return 2; }
	if (opt->fix && opt->watch) { fprintf(stderr, "pomar: --fix changes the files --watch waits on: use one of them\n"); return 2; }
	if (opt->time_trace && (opt->watch || opt->ntest_paths > 1)) {
		fprintf(stderr, "pomar: --time-trace is for one build: not with --watch, nor with several test paths\n");
		return 2;
	}
	return 0;
}

/* ---- the stages of a build, in the order main runs them ---- */

/* One build: what the code generator wrote, and what the linker gets. */
typedef struct {
	char exe[4096];
	char webdir[4096], webname[512];   /* --target web: exe is webdir/webname.wasm */
	int has_main;
	const char *ar;                    /* archiver for this target */
	int via_c;                         /* the objects come from tinygen's C through a C compiler */
	StrList gfiles;                    /* the generated objects or C files, in link order */
	Toolchain tc;
	char tflags[160];                  /* the C flags the panic-time walk needs */
	const char *lto;                   /* release link flags, NULL when LTO is off */
	const char *lto_c;                 /* release -c flags when LTO is on */
	Text cobjs, libs;                  /* the #c_source objects; then those and the libraries, as the linker takes them */
	CSources csrc;                     /* the #c_source compiles, running while the program is generated */
	char rt_obj[PATH_MAX + 8];         /* room for exe_dir and /rt.o */
	const char *cmdline;               /* the link command, for the message when it fails */
	int dsym;                          /* dsymutil wrote exe.dSYM */
} Build;

/* where this pomar is, and the std and vendor folders beside it; 0, or 1 after an error */
static int find_install(void) {
#ifdef __APPLE__
	uint32_t size = sizeof exe_dir;
	if (_NSGetExecutablePath(exe_dir, &size) != 0) {
		fprintf(stderr, "pomar: executable path exceeds %zu bytes\n", sizeof exe_dir);
		return 1;
	}
	char resolved[PATH_MAX];
	if (realpath(exe_dir, resolved)) snprintf(exe_dir, sizeof exe_dir, "%s", resolved);
	char *slash = strrchr(exe_dir, '/');
	if (slash) *slash = 0; else strcpy(exe_dir, ".");
#elif defined(_WIN32)
	DWORD n = GetModuleFileNameA(NULL, exe_path, sizeof exe_path);
	if (n == 0 || n >= sizeof exe_path) { fprintf(stderr, "pomar: executable path exceeds %zu bytes\n", sizeof exe_path); return 1; }
	slashes(exe_path);
	_setmode(_fileno(stdout), _O_BINARY); _setmode(_fileno(stderr), _O_BINARY);   /* lines end in \n everywhere: no \r\n from the text mode */
	snprintf(exe_dir, sizeof exe_dir, "%s", exe_path);
	char *slash = strrchr(exe_dir, '/');
	if (slash) *slash = 0; else strcpy(exe_dir, ".");
	/* a child of --watch or of pomar test with several paths: where its list or counts go */
	const char *watch_file = getenv("POMAR_WATCH_OUT"), *counts_file = getenv("POMAR_TEST_COUNTS");
	if (watch_file) { watch_out = fopen(watch_file, "w"); SetEnvironmentVariableA("POMAR_WATCH_OUT", NULL); }
	if (counts_file) { test_counts = fopen(counts_file, "wb"); SetEnvironmentVariableA("POMAR_TEST_COUNTS", NULL); }
#else
	ssize_t n = readlink("/proc/self/exe", exe_dir, sizeof exe_dir - 1);
	if (n > 0) { exe_dir[n] = 0; char *s = strrchr(exe_dir, '/'); if (s) *s = 0; } else strcpy(exe_dir, ".");
#endif
	const char *env_std = getenv("POMAR_STD");
	if (env_std) snprintf(std_dir, sizeof std_dir, "%s", env_std);
	else snprintf(std_dir, sizeof std_dir, "%s/../std", exe_dir);
	norm_path(std_dir);
	const char *env_vendor = getenv("POMAR_VENDOR");
	if (env_vendor) snprintf(vendor_dir, sizeof vendor_dir, "%s", env_vendor);
	else snprintf(vendor_dir, sizeof vendor_dir, "%s/../vendor", exe_dir);
	norm_path(vendor_dir);
	return 0;
}

/* pomar test with several paths: each is built and run by a child, and the counts are added up. Returns the
   exit code, or -1 in a child (Unix: the fork), which goes on to test its one path, now opt->file */
static int run_test_paths(Options *opt, int argc, char **argv) {
	/* one child per path; a child that sends no counts and fails did not build, and its errors are on stderr */
	u32 passed = 0, failed = 0, broken = 0;
	TestRuns runs = {0};
	for (int k = 0; k < opt->ntest_paths; k++) {
		fflush(stdout); fflush(stderr);
		Text sent = {0};   /* "passed failed", then with --slowest "ms id" per test */
		Ended st;
#ifdef _WIN32
		/* pomar runs itself for the one path, the counts coming back through a file */
		char counts[PATH_MAX]; snprintf(counts, sizeof counts, "%s/pomar-counts-%d-%d", tmp_dir(), (int)getpid(), k);
		SetEnvironmentVariableA("POMAR_TEST_COUNTS", counts);
		char **av = xcalloc(sizeof(char *) * (size_t)(argc + 1)); int j = 0;
		av[j++] = exe_path; av[j++] = argv[1]; av[j++] = opt->test_paths[k];
		for (int i = 3; i < argc; i++) if (!opt->is_test_path[i]) av[j++] = argv[i];
		char *line = win_cmdline(av);
		Proc pid = win_spawn(line, NULL);
		free(line); free(av);
		if (pid == NO_PROC) { fprintf(stderr, "pomar: cannot start %s\n", exe_path); return 1; }
		wait_proc(pid, &st);
		u32 n; char *text = read_file(counts, &n);
		if (text) text_add_bytes(&sent, text, n);
		free(text);
		remove(counts);
#else
		int fds[2];
		if (pipe(fds)) { perror("pomar: pipe"); return 1; }
		pid_t pid = fork();
		if (pid < 0) { perror("pomar: fork"); return 1; }
		if (pid == 0) { close(fds[0]); test_counts = fdopen(fds[1], "w"); opt->file = opt->test_paths[k]; break; }
		close(fds[1]);
		char buf[4096];
		ssize_t r;
		while ((r = read(fds[0], buf, sizeof buf)) > 0) text_add_bytes(&sent, buf, (size_t)r);
		close(fds[0]);
		wait_proc(pid, &st);
#endif
		unsigned p = 0, f = 0;
		if (sscanf(text_str(&sent), "%u %u", &p, &f) == 2) {
			passed += p; failed += f;
			char *line = strchr(sent.s, '\n');
			for (char *nl; line && (nl = strchr(line + 1, '\n')); line = nl) {
				*nl = 0;
				if (nl > line + 1 && nl[-1] == '\r') nl[-1] = 0;
				char *id;
				double ms = strtod(line + 1, &id);
				if (*id != ' ') continue;
				TestRun run = {xstrdup(id + 1), ms, 0};
				vpush(runs, run);
			}
		}
		else if (st.exited && st.code == 3) printf("skip  %s  (no tests)\n", opt->test_paths[k]);
		else if (!ended_ok(&st)) { broken++; printf("FAIL  %s  (does not build)\n", opt->test_paths[k]); }
		free(sent.s);
	}
	if (test_counts) return -1;
	if (opt->list_only) return broken ? 1 : 0;
	if (broken) printf("%u passed, %u failed, %u did not build\n", passed, failed, broken);
	else printf("%u passed, %u failed\n", passed, failed);
	print_slowest(&runs, opt->slowest);
	return failed || broken ? 1 : 0;
}

/* --target and --os: the OS and the processor the build is for, and *cross when that is not this machine.
   0, or the exit code after an error */
static int pick_target(const Options *opt, const Target **cross_out) {
	/* a --target that is this machine builds like no --target at all */
	target_os = HOST_OS;
	const Target *cross = NULL;
	if (opt->tgt && !opt->wasm) {
		tyg_target host = tyg_host_target();
		target_os = opt->tgt->os;
		if (opt->tgt->arch != host.arch || opt->tgt->tos != host.os || strcmp(opt->tgt->os, HOST_OS)) cross = opt->tgt;
	}
	if (cross) {
		gen_arch = cross->arch; gen_os = cross->tos;
		gen_dwarf = cross->tos == TYG_OS_WINDOWS;  /* zig links with MinGW's lld, which reads DWARF, not CodeView */
		if ((opt->is_run || opt->is_test) && cross->tos == TYG_OS_DARWIN) {
			fprintf(stderr, "pomar: a %s program can't run on this machine; pomar build it and copy it to a Mac\n", cross->name);
			return 1;
		}
	}
	/* the wasm build compiles x86-64 C (-D__x86_64__), whatever this machine is */
	else if (opt->wasm) gen_arch = TYG_ARCH_X64, gen_os = (int)tyg_host_target().os;
#ifdef _WIN32
	else gen_dwarf = !toolchain(opt->cc_name).msvc;   /* gcc's ld and the runtime's unwinder read DWARF, like zig's lld */
#endif
	if (opt->os_flag) {
		if (!opt->is_check) { fprintf(stderr, "pomar: --os is for pomar check: a build is for its --target\n"); return 2; }
		if (strcmp(opt->os_flag, "linux") && strcmp(opt->os_flag, "android") && strcmp(opt->os_flag, "macos") && strcmp(opt->os_flag, "windows") && strcmp(opt->os_flag, "wasm")) {
			fprintf(stderr, "pomar: --os takes linux, android, macos, windows or wasm\n"); return 2;
		}
		files_os = opt->os_flag;
	} else files_os = opt->wasm ? "wasm" : target_os;
	build_release = opt->release; build_wasm = opt->wasm; build_memtrace = opt->memtrace;
	build_arch = (cross ? cross->arch : tyg_host_target().arch) == TYG_ARCH_ARM64 ? "arm64" : "x64";
	*cross_out = cross;
	return 0;
}

/* A directory named on the command line is a project: finds its main file, which opt->file becomes, its
   name, and for pomar test and pomar check dir the modules to load (test_mods) under *test_root. 0, or 1 */
static int find_root_file(Options *opt, char *project_name, size_t cap, StrList *test_mods, const char **test_root) {
	/* A std module named directly must have the same key and builtin identity as its import. */
	if (opt->is_test || opt->is_check) {
		char file[PATH_MAX], std[PATH_MAX];
		if (real_path(opt->file, file) && real_path(std_dir, std)) {
			size_t n = strlen(std);
			if (!strncmp(file, std, n) && (!file[n] || file[n] == '/')) {
				char *path = xrealloc(NULL, strlen(std_dir) + strlen(file + n) + 1);
				strcpy(path, std_dir); strcat(path, file + n);
				opt->file = path;
			}
		}
	}
	struct stat sb;
	if (stat(opt->file, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		/* a directory: the output is named after it, like go build */
		char real[PATH_MAX];
		if (!real_path(opt->file, real)) snprintf(real, sizeof real, "%s", opt->file);
		const char *b = strrchr(real, '/');
		snprintf(project_name, cap, "%s", b && b[1] ? b + 1 : "main");
		/* a folder module named as . or .. lacks its folder name in the path: resolve it so load_module sees dir/dir.pmr */
		if (!is_folder_module(opt->file) && is_folder_module(real)) opt->file = xstrdup(real);
		if (opt->is_test) {
			find_test_modules(opt->file, test_mods);
			if (!test_mods->n) { fprintf(stderr, "pomar: no _test.pmr file in %s\n", opt->file); return 1; }
			*test_root = opt->file;
			char first[PATH_MAX]; snprintf(first, sizeof first, "%s.pmr", test_mods->v[0]);
			opt->file = xstrdup(first);
		} else if (opt->is_check || lib_build) {
			if (opt->is_check) find_check_modules(opt->file, test_mods);
			else find_lib_modules(opt->file, test_mods);
			if (!test_mods->n) { fprintf(stderr, "pomar: no .pmr file in %s\n", opt->file); return 1; }
			load_tests = opt->is_check;
			char first[PATH_MAX]; snprintf(first, sizeof first, "%s.pmr", test_mods->v[0]);
			char *main_file = find_main(opt->file, 1);
			if (!main_file) check_need_main = 0;   /* a library: no file of it is the program */
			*test_root = opt->file;
			opt->file = main_file ? main_file : xstrdup(first);
		} else opt->file = find_main(opt->file, 0);
	} else {
		/* a file named directly inside the current folder module (e.g. pomar check lsp.pmr from tools/lsp) */
		char *dir = dir_of(opt->file), rdir[PATH_MAX], rfile[PATH_MAX];
		if (!is_folder_module(dir) && real_path(dir, rdir) && is_folder_module(rdir) && real_path(opt->file, rfile))
			opt->file = xstrdup(rfile);
		free(dir);
	}
	return 0;
}

/* a --flag no build::flag asks for is a warning */
static void warn_unasked_flags(void) {
	for (u32 i = 0; i < n_build_flags && !n_errors; i++) {
		StrId f = intern(build_flags[i], (u32)strlen(build_flags[i]));
		u32 k = 0;
		while (k < build_flags_asked.n && build_flags_asked.v[k] != f) k++;
		if (k == build_flags_asked.n) fprintf(stderr, "pomar: warning: --flag %s, and no build::flag(\"%s\") asks for it\n", build_flags[i], build_flags[i]);
	}
}

/* the tests: "module.test_name" is what the binary is asked for; the name shown drops the module unless another test has the same name */
static void name_tests(char ***ids_out, char ***names_out) {
	char **ids = xcalloc(sizeof(char *) * (test_decls.n + 1)), **names = xcalloc(sizeof(char *) * (test_decls.n + 1));
	for (u32 k = 0; k < test_decls.n; k++) {
		Decl *dd = &decls.v[test_decls.v[k]];
		char id[1024]; snprintf(id, sizeof id, "%s.%s", str_of(mods.v[dd->mod].name), str_of(dd->name));
		ids[k] = xstrdup(id);
		int dup = 0;
		for (u32 j = 0; j < test_decls.n; j++) dup |= j != k && decls.v[test_decls.v[j]].name == dd->name;
		names[k] = dup ? ids[k] : (char *)str_of(dd->name);
	}
	*ids_out = ids; *names_out = names;
}

/* keeps the tests named in ids (when given) whose id holds part (when given) */
static void keep_tests(char **ids, char **names, const StrList *only, const char *part) {
	u32 kept = 0;
	for (u32 k = 0; k < test_decls.n; k++) {
		if ((only && !has_id(only->v, only->n, ids[k])) || (part && !strstr(ids[k], part))) continue;
		test_decls.v[kept] = test_decls.v[k]; ids[kept] = ids[k]; names[kept] = names[k];
		kept++;
	}
	test_decls.n = kept;
}
/* --failed with nothing to run: that is no failure */
static int no_failed_tests(const Options *opt, const char *path) {
	if (opt->out) {
		fprintf(stderr, "pomar: --failed has no failed test to build for %s, so -o %s is not written\n", path, opt->out);
		return 1;
	}
	if (opt->run_filter) printf("no failed tests recorded for %s that match --run %s\n", path, opt->run_filter);
	else printf("no failed tests recorded for %s\n", path);
	if (test_counts) { TestRuns none = {0}; report_tests(0, 0, &none, 0); }
	return 0;
}

/* where the program goes: b->exe, and for --target web the folder and the name of the page; 0, or 1 */
static int name_output(const Options *opt, const char *project_name, Build *b) {
	const char *ext = opt->wasm ? ".wasm" : !strcmp(target_os, "windows") ? ".exe" : "";
	if (opt->out) { if (!FITS(b->exe, sizeof b->exe - 16, "%s", opt->out)) return too_long(opt->out); }   /* room for .15.c */
	else if (build_shared || build_archive) {
		const char *suffix = build_shared ? (!strcmp(target_os, "macos") ? ".dylib" : ".so")
		                   : !strcmp(target_os, "windows") && toolchain(opt->cc_name).msvc ? ".lib" : ".a";
		const char *prefix = !strcmp(suffix, ".lib") ? "" : "lib";
		const char *base = strrchr(opt->file, '/'); base = base ? base + 1 : opt->file;
		const char *dot = strrchr(base, '.');
		if (project_name[0]) snprintf(b->exe, sizeof b->exe, "%s%s%s", prefix, project_name, suffix);
		else snprintf(b->exe, sizeof b->exe, "%.*s%s%.*s%s", (int)(base - opt->file), opt->file,
		              prefix, dot ? (int)(dot - base) : (int)strlen(base), base, suffix);
	}
	else if (opt->is_test) {
		const char *base = strrchr(opt->file, '/'); base = base ? base + 1 : opt->file;
		const char *nm = project_name[0] ? project_name : base;
		int nl = project_name[0] ? (int)strlen(nm) : ends_with(nm, ".pmr") ? (int)strlen(nm) - 4 : (int)strlen(nm);
		if (!FITS(b->exe, sizeof b->exe - 16, "%s/pomar-test-%d-%.*s%s", tmp_dir(), (int)getpid(), nl, nm, ext)) return too_long(tmp_dir());
	}
	else if (project_name[0]) {
		if (opt->is_run) {
			if (!FITS(b->exe, sizeof b->exe - 16, "%s/pomar-run-%d-%s%s", tmp_dir(), (int)getpid(), project_name, ext)) return too_long(tmp_dir());
		}
		else snprintf(b->exe, sizeof b->exe, "%s%s", project_name, ext);
	} else {
		const char *base = strrchr(opt->file, '/'); base = base ? base + 1 : opt->file;
		const char *dot = strrchr(base, '.');
		if (opt->is_run) {
			if (!FITS(b->exe, sizeof b->exe - 16, "%s/pomar-run-%d-%.*s%s", tmp_dir(), (int)getpid(), dot ? (int)(dot - base) : (int)strlen(base), base, ext)) return too_long(tmp_dir());
		}
		else snprintf(b->exe, sizeof b->exe, "%.*s%s", dot ? (int)(dot - opt->file) : (int)strlen(opt->file), opt->file, ext);
	}
	/* --target web: exe is outdir/name.wasm, the page goes beside it */
	if (opt->web) {
		if (project_name[0]) snprintf(b->webname, sizeof b->webname, "%s", project_name);
		else {
			const char *base = strrchr(opt->file, '/'); base = base ? base + 1 : opt->file;
			const char *dot = strrchr(base, '.');
			snprintf(b->webname, sizeof b->webname, "%.*s", dot ? (int)(dot - base) : (int)strlen(base), base);
		}
		if (opt->out) snprintf(b->webdir, sizeof b->webdir, "%s", opt->out); else snprintf(b->webdir, sizeof b->webdir, "%s-web", b->webname);
		size_t l = strlen(b->webdir);
		while (l > 1 && b->webdir[l - 1] == '/') b->webdir[--l] = 0;
		if (mkdirs(b->webdir)) { fprintf(stderr, "pomar: cannot create %s\n", b->webdir); return 1; }
		snprintf(b->exe, sizeof b->exe, "%s/%s.wasm", b->webdir, b->webname);
	}
	return 0;
}

/* The front end's memory that code generation never reads, given back before its workers start: the source text
   (positions come from the line tables), the token values (the nodes hold what they named) and the checker's
   own tables. A diagnostic after this still has its file, line and column. */
static void free_front_end(void) {
	prepare_line_starts();
	for (u32 m = 0; m < mods.n; m++) { free(mods.v[m].src); mods.v[m].src = NULL; }
	free(tok_val.v); memset(&tok_val, 0, sizeof tok_val);
	check_free_scratch();
}

/* The syntax tree, the tokens, the checker's tables and the embedded files' bytes, given back once the program
   is generated and the link is set up: the C compiler, the linker and the program then run without them. The
   names, the modules and the line tables stay. wasm keeps them: its JS files are found in the tree after the link */
static void free_compiler_tables(void) {
	ZONE("free compiler tables", NULL);
	free(nodes.v); memset(&nodes, 0, sizeof nodes);
	free(extra.v); memset(&extra, 0, sizeof extra);
	free(case_checks.v); memset(&case_checks, 0, sizeof case_checks);
	free(toks.v); memset(&toks, 0, sizeof toks);
	free(nums.v); memset(&nums, 0, sizeof nums);
	sema_tables_free();
	for (u32 e = 0; e < embeds.n; e++) { free(embeds.v[e].bytes); embeds.v[e].bytes = NULL; }
#ifdef __GLIBC__
	malloc_trim(0);   /* glibc keeps freed heap pages: two thirds of what pomar holds here, ~4 ms on 130k lines */
#endif
	ZONE_END();
}

/* path relative to the directory dir, NULL when they share no directory but the root */
static const char *path_from(const char *path, const char *dir) {
	size_t common = 0, n = strlen(dir);
	if (!strncmp(path, dir, n) && path[n] == '/') return path + n + 1;
	for (size_t i = 0; dir[i] && dir[i] == path[i]; i++) if (dir[i] == '/') common = i + 1;
	if (common <= 1 || (common == 3 && path[1] == ':')) return NULL;
	Text up = {0};   /* one ../ per directory of dir past the shared ones */
	for (const char *c = dir + common; *c; c++) if (c == dir + common || *c == '/') text_add(&up, "../");
	return xfmt("%s%s", text_str(&up), path + common);
}

/* --release: a source path as panics, traces and debug info name it, so no build machine's absolute path goes into the
   program: std/... and vendor/...; another absolute path relative to the current directory when under it, else to the
   main file's directory, else its file name; a relative path as it is */
static const char *trimmed_path(const char *path, const char *cwd, const char *main_dir) {
	if (path[0] != '/' && !(path[0] && path[1] == ':')) return path;
	const char *roots[2] = {std_dir, vendor_dir}, *names[2] = {"std", "vendor"};
	for (int r = 0; r < 2; r++) {
		size_t n = strlen(roots[r]);
		if (!strncmp(path, roots[r], n) && path[n] == '/') return xfmt("%s%s", names[r], path + n);
	}
	size_t n = strlen(cwd);
	if (!strncmp(path, cwd, n) && path[n] == '/') return path + n + 1;
	const char *rel = path_from(path, main_dir), *base = strrchr(path, '/');
	return rel ? rel : base + 1;
}

/* the code generator's switches, then the program as b->gfiles; 0, or 1 */
static int generate(const Options *opt, Build *b) {
	/* the objects come from tinygen directly, or from tinygen's C through a C compiler */
	b->via_c = opt->use_cc || opt->release || opt->emit_c || opt->wasm;
	gen_release = opt->release;
	char cwd[PATH_MAX], main_dir[PATH_MAX];
	if (opt->release && mods.n && real_path(".", cwd) && real_path(dir_of(mods.v[0].path), main_dir)) {
		gen_paths = xcalloc(sizeof *gen_paths * (mods.n + 1));
		for (u32 m = 0; m < mods.n; m++) gen_paths[m] = trimmed_path(mods.v[m].path, cwd, main_dir);
	}
	gen_unchecked = opt->unchecked;
	gen_trace = opt->trace >= 0 ? opt->trace : !opt->release;   /* panics print the call chain: on in debug, off in release */
	if (opt->memtrace) gen_trace = 1;   /* the recorder walks frames and needs the name table */
	gen_memtrace = opt->memtrace;
	gen_shared = opt->shared || opt->archive;
	b->has_main = main_decl != NONE;
	gen_free_modules = opt->is_run || opt->is_test || opt->release;
	/* the runtime names the frames from DWARF, which MSVC's link keeps too, as .debug_i and so on */
	if (gen_trace && !opt->wasm && !strcmp(target_os, "windows")) gen_dwarf = 1;
	gen_shadow = gen_trace && opt->wasm;   /* wasm keeps a shadow stack; native walks the frame pointers at panic time */
	gen_trace_slots = 65536;               /* the size of the runtime's frame array under wasm */
	free_front_end();
	phase_begin("codegen");
	if (gen_program(b->exe, b->via_c, opt->wasm ? 1 : opt->jobs, opt->wasm, &b->gfiles)) return 1;
	{
		char threads[64];
		if ((u32)gen_threads == b->gfiles.n) snprintf(threads, sizeof threads, " (%d thread%s)", gen_threads, gen_threads == 1 ? "" : "s");
		else snprintf(threads, sizeof threads, " (%d thread%s, %u files)", gen_threads, gen_threads == 1 ? "" : "s", b->gfiles.n);
		phase_end(threads);
	}
	return 0;
}

/* ThinLTO for Clang/LLVM drivers (macOS, Linux clang/zig, Android NDK, cross-Linux);
   parallel GCC LTO on native Linux GCC. Cross macOS/Windows zig cc lack LTO linker support. */
static void release_lto(const Options *opt, const Target *cross, Build *b) {
	b->lto = b->lto_c = NULL;
	if (!opt->release || gen_trace || b->tc.msvc || opt->wasm || build_archive) return;
	if (cross) {
		if (!opt->cc_given && (is_android(cross) || !strcmp(target_os, "linux"))) {
			b->lto_c = "-O2 -flto=thin";
			b->lto = " -flto=thin";
		}
		return;
	}
	int is_linux = !strcmp(target_os, "linux");
	if (!is_linux && strcmp(target_os, "macos")) return;
	/* GCC can print its driver specs without compiling anything; Clang cannot. */
	if (run_command(xfmt("%s -dumpspecs >/dev/null 2>&1", b->tc.cc))) {
		/* Some drivers (zig cc) reject mold's flags and supply their own linker. */
		if (is_linux && b->tc.ld[0] && run_command(xfmt("%s%s -w -E -x c /dev/null >/dev/null 2>&1", b->tc.cc, b->tc.ld)))
			b->tc.ld[0] = 0;
		b->lto_c = "-O2 -flto=thin";
		b->lto = " -flto=thin";
		return;
	}
	if (!is_linux) return;
	/* GCC LTO with lld fails (undefined main): keep a found lld out, mold stays. */
	if (!strcmp(b->tc.ld, " -fuse-ld=lld")) b->tc.ld[0] = 0;
	b->lto_c = "-O2 -flto";
	/* GCC puts the output name in its LTO makefile. Even one partition can use make
	   under a parent jobserver; skip the partitioning stage for paths it could misread. */
	if (b->exe[strspn(b->exe, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-")]) { b->lto = " -flto -flto-partition=none"; return; }
	if (opt->jobs == 1) { b->lto = " -flto -flto-partition=one"; return; }
	if (opt->jobs > 1) { b->lto = xfmt(" -flto=%d", opt->jobs); return; }
	b->lto = " -flto=auto";
}

/* the C compiler and archiver for the target, and the wasm tools; 0, or 1. Nothing here reads what generate decides,
   so the #c_source compiles can start before it */
static int setup_toolchain(const Options *opt, const Target *cross, Build *b) {
	b->ar = cross && !is_android(cross) && !opt->cc_given ? "zig ar" : "ar";
	if (is_android(cross) && !opt->cc_given) {
		memset(&b->tc, 0, sizeof b->tc);
		char clang[PATH_MAX];
		if (!android_clang(cross, clang, sizeof clang)) {
			fprintf(stderr, "pomar: --target %s needs Android's NDK: none in $ANDROID_NDK_HOME or in the SDK's ndk folder "
				"($ANDROID_HOME, else ~/Android/Sdk). Install it with Android Studio's SDK Manager, or: sdkmanager \"ndk;<version>\"\n", cross->name);
			return 1;
		}
		if (!FITS(b->tc.cc, sizeof b->tc.cc, "%s", quoted("%s", clang))) return too_long(clang);
	} else if (cross && !opt->cc_given) {  /* zig links with its own lld; its -O0 turns on UBSan, which cc does not */
		memset(&b->tc, 0, sizeof b->tc);
		char zig[PATH_MAX];
		if (!find_on_path("zig", zig, sizeof zig)) {
			fprintf(stderr, "pomar: --target %s needs zig on PATH: zig cc compiles the C and links for another machine "
				"(https://ziglang.org/download/; Windows: winget install zig.zig). Or name a cross compiler with --cc=name\n", cross->name);
			return 1;
		}
		snprintf(b->tc.cc, sizeof b->tc.cc, "zig cc -target %s -fno-sanitize=undefined", cross->zig);
	} else b->tc = toolchain(opt->cc_name);
	if (build_archive && is_android(cross)) {
		char ccpath[PATH_MAX];
		int found = opt->cc_given ? find_on_path(opt->cc_name, ccpath, sizeof ccpath) : android_clang(cross, ccpath, sizeof ccpath);
		if (found) {
			char *ar = xfmt("%s/llvm-ar", dir_of(ccpath));
			if (access(ar, X_OK) == 0) b->ar = quoted("%s", ar);
		}
	}
	if (!cross && !opt->wasm && !strcmp(target_os, "macos")) b->tc.brew = homebrew_prefix();
	if (opt->wasm && !find_wasm_tools(0)) return 1;
	return 0;
}

/* starts the #c_source compiles. 256 at once, as before: the C files are many and small, and a smaller window
   starts the biggest ones late (BearSSL cold: 24 at once 1100 ms, 64 510 ms, 256 270 ms) */
static int start_c(const Options *opt, const Target *cross, Build *b) {
	b->csrc.cap = 256;
	ZONE("#c_source", NULL);
	int bad = start_c_sources(&b->tc, opt->wasm, opt->release, !cross && !opt->wasm && !opt->cc_given, &b->cobjs, &b->csrc);
	ZONE_END();
	return bad;
}

/* what the link needs besides the generated files: the toolchain's flags, the libraries, the runtime for the
   target; 0, or 1. The #c_source objects are in b->cobjs by now */
static int prepare_link(const Options *opt, const Target *cross, Build *b) {
	/* Linux raises the stack limit at start for the trace's deep recursion; Windows sets it at link time */
	if (!strcmp(target_os, "windows") && gen_trace && !opt->wasm)
		strncat(b->tc.ld, b->tc.msvc ? " /STACK:268435456" : " -Wl,--stack,268435456", sizeof b->tc.ld - strlen(b->tc.ld) - 1);
	/* the panic-time walk needs frame pointers, no tail calls, and a DWARF 4 line table (the C
	   compiler's, from tinygen's #line); inlining by -O2 still merges frames */
	if (gen_trace && !opt->wasm && !b->tc.msvc) {
		snprintf(b->tflags, sizeof b->tflags, " -g -gdwarf-4 -fno-omit-frame-pointer -fno-optimize-sibling-calls");
		/* Apple clang at -O2 inlines every function into pmr_entry, and -dead_strip then drops
		   their symbols: no frame left to name. Inline only what is marked inline. */
		if (opt->release && !strcmp(target_os, "macos")) strncat(b->tflags, " -fno-inline-functions", sizeof b->tflags - strlen(b->tflags) - 1);
	}
	if ((build_shared || build_archive) && !b->tc.msvc && !opt->wasm)
		strncat(b->tflags, " -fPIC", sizeof b->tflags - strlen(b->tflags) - 1);
	/* the generated files are one program: without LTO a small function is inlined only where it happens
	   to share a file with its caller. Off with the call chain, which needs its frames. */
	release_lto(opt, cross, b);
	ZONE("find libraries", NULL);
	Text libs = {0};
	int no_libs = collect_libraries(&b->tc, opt->wasm, &libs);
	ZONE_END();
	if (no_libs) return 1;
	snprintf(b->rt_obj, sizeof b->rt_obj, "%s/rt.o", exe_dir);
	ZONE("runtime for the target", NULL);
	/* the prebuilt build/rt.o is a program's: a library compiles its own */
	int no_rt = 0;
	if (opt->wasm) no_rt = wasm_runtime(b->rt_obj, sizeof b->rt_obj);
	else if (build_archive || (build_shared && !opt->release))
		no_rt = lib_runtime(&b->tc, opt->release, gen_trace, !b->has_main, b->tflags, b->rt_obj, sizeof b->rt_obj);
	else if (cross && !opt->release) no_rt = cross_runtime(&b->tc, b->rt_obj, sizeof b->rt_obj);
	ZONE_END();
	if (no_rt) return 1;
	/* the module's C objects link before the libraries they may need */
	text_add(&b->libs, "%s%s", text_str(&b->cobjs), text_str(&libs));
	return 0;
}

#ifdef __linux__
/* Eight threads helped on the measured multi-MiB debug links of large programs.
   Use generated object bytes so a high -j or a fixed runtime/library size cannot make Hello large.
   A failed affinity query (a kernel mask wider than cpu_set_t) keeps four. */
static int more_mold_threads(const StrList *objects, int jobs) {
	if (jobs > 0 && jobs < 8) return 0;
	cpu_set_t cpus;
	if (sched_getaffinity(0, sizeof cpus, &cpus) != 0 || CPU_COUNT(&cpus) < 8) return 0;
	off_t remaining = 4 * 1024 * 1024;
	for (u32 i = 0; i < objects->n; i++) {
		struct stat sb;
		if (stat(objects->v[i], &sb) != 0 || sb.st_size <= 0) continue;
		if (sb.st_size >= remaining) return 1;
		remaining -= sb.st_size;
	}
	return 0;
}
#endif

/* A native Linux debug build with the default cc and mold starts ld.mold itself, with what cc -### says cc would
   hand it: some 5 ms less than sh, cc and collect2. The probe always asks for four threads; a large link
   launches with eight. The command line when it linked; NULL when the build is not one of those, or the link
   failed: then cc links as always, and its errors are the ones shown */
static char *link_direct(const Options *opt, const Target *cross, const Build *b) {
#ifdef __linux__
	if (cross || opt->release || opt->wasm || build_shared || build_archive || opt->use_cc || (opt->cc_name && *opt->cc_name)
		|| strcmp(target_os, "linux") || strcmp(b->tc.ld, mold_flags)) return NULL;
	StrList inputs = {0};
	for (u32 k = 0; k < b->gfiles.n; k++) list_push(&inputs, b->via_c ? xfmt("%s.o", b->gfiles.v[k]) : b->gfiles.v[k]);
	int more_threads = gen_trace && !b->via_c && more_mold_threads(&inputs, opt->jobs);
	list_push(&inputs, b->rt_obj);
	/* the system libraries go last: GNU ld --as-needed drops one named before the objects that need it */
	return link_directly(&inputs, xfmt("%s -lm -lpthread", text_str(&b->libs)), b->exe, more_threads);
#else
	(void)opt; (void)cross; (void)b;
	return NULL;
#endif
}

/* compiles the generated C when the build goes through C, then links; the linker's exit code */
static int compile_and_link(const Options *opt, const Target *cross, Build *b) {
	Text objs = {0};
	int rc = 0;
	phase_begin(b->via_c ? "C compile and link" : "link");
	if (b->via_c && !opt->wasm) {
		/* compile the C files, -j at a time (else one per CPU, at most 16), then link */
		ZONE("C compile", NULL);
		u32 window = opt->jobs > 0 ? (u32)opt->jobs : (u32)pmr_cpus();
		if (opt->jobs <= 0 && window > 16) window = 16;
#ifdef _WIN32
		if (window > MAXIMUM_WAIT_OBJECTS) window = MAXIMUM_WAIT_OBJECTS;
#endif
		Proc procs[GEN_MAX_FILES];
		u32 files[GEN_MAX_FILES];
		for (u32 k = 0, live = 0; k < b->gfiles.n || live; ) {
			if (live == window || k == b->gfiles.n) {
				Ended st;
				u32 slot = wait_compiler(procs, live, &st);
				if (!ended_ok(&st)) rc = 1;
				if (b->tc.msvc) show_cl_output(xfmt("%s.log", b->gfiles.v[files[slot]]));
				live--;
				procs[slot] = procs[live]; files[slot] = files[live];
				continue;
			}
			const char *cfile = quoted("%s", b->gfiles.v[k]);
			char *cmd = b->tc.msvc ? xfmt("%s /nologo /c /w %s %s %s", b->tc.cc, opt->release ? "/O2" : "/Od /Z7", cfile, quoted("/Fo%s.o", b->gfiles.v[k]))
				: xfmt("%s -c -w %s%s %s -o %s", b->tc.cc, b->lto_c ? b->lto_c : opt->release ? "-O2" : "-O0 -g", b->tflags, cfile, quoted("%s.o", b->gfiles.v[k]));
			if (gen_trace) repeat_line_directives(b->gfiles.v[k]);
			Proc p = b->tc.msvc ? spawn_cl(cmd, xfmt("%s.log", b->gfiles.v[k])) : spawn_command(cmd);
			if (p != NO_PROC) { procs[live] = p; files[live++] = k; }
			else {
				rc = 1;
				if (b->tc.msvc) show_cl_output(xfmt("%s.log", b->gfiles.v[k]));
			}
			text_add(&objs, " %s", quoted("%s.o", b->gfiles.v[k]));
			k++;
		}
		ZONE_END();
	} else for (u32 k = 0; k < b->gfiles.n; k++) text_add(&objs, " %s", quoted("%s", b->gfiles.v[k]));
	ZONE("linker", NULL);
	const char *exe = quoted("%s", b->exe), *rt_obj = quoted("%s", b->rt_obj), *rt_c = quoted("%s/../rt/rt.c", exe_dir);
	const char *libs = text_str(&b->libs);
	if (rc) b->cmdline = "(C compile of the generated files)";
	else if (opt->wasm) {
		/* tinygen writes x86-64 C; the code only assumes 8-byte pointer slots, which wasm32 code reads as uintptr_t */
		const char *obj = quoted("%s.o", b->gfiles.v[0]);
		b->cmdline = xfmt("%s -O2 -w -ffreestanding -nostdlibinc -D__x86_64__ %s -c %s -o %s",
			wasm_cc, quoted("-I%s/../rt/wasm/include", exe_dir), quoted("%s", b->gfiles.v[0]), obj);
		rc = run_command(b->cmdline);
		if (!rc) {
			Text wexp = {0};
			text_add(&wexp, "--export=pmr_start");
			for (u32 k = 0; k < export_decls.n; k++) {
				u32 d = export_decls.v[k];
				Sig *s = &sigs.v[decls.v[d].aux];
				text_add(&wexp, " --export=%s", str_of(s->link != NONE ? s->link : decls.v[d].name));
			}
			b->cmdline = xfmt("%s -m wasm32 --no-entry --allow-undefined %s --max-memory=4294967296 "
				"-z stack-size=8388608 %s %s%s -o %s", wasm_ld, text_str(&wexp), obj, rt_obj, text_str(&b->cobjs), exe);
			rc = run_command(b->cmdline);
		}
		char o[4200]; snprintf(o, sizeof o, "%s.o", b->gfiles.v[0]); remove(o);
	} else if (build_archive) {
		remove(b->exe);   /* ar replaces named members but would keep members absent from this build */
		if (b->tc.msvc) b->cmdline = xfmt("%s /lib /nologo %s%s%s %s", b->tc.link, quoted("/out:%s", b->exe), text_str(&objs), text_str(&b->cobjs), rt_obj);
		else b->cmdline = xfmt("%s rcs %s%s%s %s", b->ar, exe, text_str(&objs), text_str(&b->cobjs), rt_obj);
		rc = run_command(b->cmdline);
	} else {
		/* release links the runtime compiled at -O2 with the program; otherwise the prebuilt one */
		/* drop the C sections nothing calls: most of BearSSL in a program with no TLS */
		const char *gc = b->tc.msvc ? "" : !strcmp(target_os, "macos") ? " -Wl,-dead_strip" : " -Wl,--gc-sections";
		/* Android's C library holds the threads itself: it has no libpthread */
		const char *syslibs = !strcmp(target_os, "android") ? "-lm" : "-lm -lpthread";   /* after every object and #c_lib */
		if (build_shared && strcmp(target_os, "android") && strcmp(target_os, "macos")) syslibs = xfmt("%s -ldl", syslibs);
		/* a library: -shared, its SONAME (its file's name, which Android requires), dladdr from libdl where
		   glibc is older than 2.34, and its runtime compiled for one (pomar_main for main) */
		const char *so_base = strrchr(b->exe, '/'); so_base = so_base ? so_base + 1 : b->exe;
		const char *shared = !build_shared ? ""
			: !strcmp(target_os, "macos") ? xfmt(" -dynamiclib -Xlinker -install_name -Xlinker %s", quoted("@rpath/%s", so_base))
			: xfmt(" -shared -Xlinker -soname -Xlinker %s", quoted("%s", so_base));
		const char *rt_shared = !build_shared ? "" : b->has_main ? " -fPIC -fvisibility=hidden -DPMR_SHARED"
		                                       : " -fPIC -fvisibility=hidden -DPMR_SHARED -DPMR_NO_MAIN";
		const char *direct = NULL;   /* the command line when ld.mold linked without cc */
		/* the objects go after /link: cl would warn about each .o name, the linker takes any */
		if (b->tc.msvc && opt->release)
			/* /out: and not /Fe: cl would put .exe on a name with no extension, which the debug link does not */
			b->cmdline = xfmt("%s /nologo /O2 /w /DPMR_RELEASE%s %s %s /link %s%s%s%s",
				b->tc.cc, gen_trace ? " /DPMR_TRACE" : "", rt_c, quoted("/Fo%s.rt.obj", b->exe), quoted("/out:%s", b->exe), b->tc.ld, text_str(&objs), libs);
		else if (b->tc.msvc) b->cmdline = xfmt("%s /nologo%s %s%s %s%s", b->tc.link, b->tc.ld, quoted("/out:%s", b->exe), text_str(&objs), rt_obj, libs);
		else if (opt->release) {
			b->cmdline = xfmt("%s%s%s%s -O2%s -w -DPMR_RELEASE%s%s%s %s %s%s %s -o %s",
				b->tc.cc, b->tc.ld, gc, shared, b->lto ? b->lto : "", gen_trace ? " -DPMR_TRACE" : "", rt_shared, b->tflags, text_str(&objs), rt_c, libs, syslibs, exe);
		} else {
			b->cmdline = xfmt("%s%s%s%s %s %s%s %s -o %s", b->tc.cc, b->tc.ld, gc, shared, text_str(&objs), rt_obj, libs, syslibs, exe);
			direct = link_direct(opt, cross, b);
		}
		rc = direct ? 0 : b->tc.msvc && opt->release ? run_cl(b->cmdline, xfmt("%s.log", b->exe)) : run_command(b->cmdline);
		if (direct) b->cmdline = direct;
		/* a prebuilt rt.o from another machine may not link here: build it from rt/rt.c with this C compiler, once, and retry */
		if (rc != 0 && !b->tc.msvc && !opt->release && !cross && !build_shared && cross_runtime(&b->tc, b->rt_obj, sizeof b->rt_obj) == 0) {
			fprintf(stderr, "pomar: the link failed; retrying with the runtime compiled here (%s)\n", b->rt_obj);
			b->cmdline = xfmt("%s%s%s %s %s%s %s -o %s", b->tc.cc, b->tc.ld, gc, text_str(&objs), quoted("%s", b->rt_obj), libs, syslibs, exe);
			rc = run_command(b->cmdline);
		}
	}
	ZONE_END();
	/* macOS keeps the DWARF in the objects, removed below: dsymutil gathers it into <exe>.dSYM,
	   where the panic-time walk reads the lines */
#ifdef __APPLE__
	b->dsym = rc == 0 && gen_trace && !build_archive && !opt->wasm && !cross && !strcmp(target_os, "macos");
	if (b->dsym) {
		if (run_command(xfmt("dsymutil %s 2> /dev/null", exe))) b->dsym = 0;   /* no dsymutil: the chain just has no lines */
	}
#endif
	phase_end("");
	return rc;
}

/* the generated files and the objects made of them, once the program is linked */
static void remove_build_files(const Options *opt, const Build *b) {
	for (u32 k = 0; k < b->gfiles.n; k++) {
		if (!opt->emit_c) remove(b->gfiles.v[k]);
		if (b->via_c && !opt->wasm) { char o[4200]; snprintf(o, sizeof o, "%s.o", b->gfiles.v[k]); remove(o); }
	}
	if (b->tc.msvc && opt->release) { char o[4200]; snprintf(o, sizeof o, "%s.rt.obj", b->exe); remove(o); }
}

/* pomar run: the program with the arguments after --, then its exit code */
static int run_program(const Options *opt, const Target *cross, Build *b, int argc, char **argv) {
	char **av = xcalloc(sizeof(char *) * (size_t)(argc + 2));
	int k = 0;
	av[k++] = b->exe;
	for (int i = opt->run_args; i < argc; i++) av[k++] = argv[i];
	av[k] = NULL;
	fflush(stdout);
	Proc pid = spawn_program(av, opt->wasm, cross, NULL);
	Ended status;
	int started = wait_proc(pid, &status);
	remove_exe(b->exe, b->dsym);
	if (!started) return 1;
#ifdef _WIN32
	return status.code;
#else
	return status.exited ? status.code : 128 + status.sig;
#endif
}

/* ---- main ---- */

int main(int argc, char **argv) {
	if (find_install()) return 1;
	if (argc >= 2 && (!strcmp(argv[1], "version") || !strcmp(argv[1], "--version"))) {
		if (argc == 2) { printf("pomar %s\n", POMAR_VERSION); return 0; }
		usage(argc == 3 && is_help(argv[2]));
	}
	if (argc >= 2 && !strcmp(argv[1], "doctor")) {
		if (argc == 2) return doctor_main(argv[0]);
		usage(argc == 3 && is_help(argv[2]));
	}
	if (argc >= 2 && !strcmp(argv[1], "fmt")) return fmt_main(argc - 2, argv + 2);
	if (argc >= 2 && !strcmp(argv[1], "api")) return api_main(argc - 2, argv + 2);
	if (argc >= 2 && !strcmp(argv[1], "audit")) return audit_main(argc - 2, argv + 2);
	if (argc >= 2 && (is_help(argv[1]) || !strcmp(argv[1], "help") || (argc >= 3 && is_help(argv[2])))) usage(1);
	if (argc >= 2 && (!strcmp(argv[1], "build") || !strcmp(argv[1], "run") || !strcmp(argv[1], "check") || !strcmp(argv[1], "test"))) {
		for (int i = 2; i < argc && strcmp(argv[i], "--"); i++) if (is_help(argv[i])) usage(1);
	}
	/* pomar test with no path tests the current folder, as pomar fmt formats it */
	if (argc >= 2 && !strcmp(argv[1], "test") && (argc < 3 || argv[2][0] == '-')) {
		static char here[] = ".";
		char **with_here = xcalloc(sizeof(char *) * (size_t)(argc + 2));
		with_here[0] = argv[0]; with_here[1] = argv[1]; with_here[2] = here;
		for (int i = 2; i < argc; i++) with_here[i + 1] = argv[i];
		argv = with_here; argc++;
	}
	if (argc < 3) usage(0);

	Options opt;
	int code = parse_options(argc, argv, &opt);
	if (code) return code;
	if (opt.watch) watch_loop(opt.file, argc, argv);
	if (!opt.is_test && (opt.run_filter || opt.verbose || opt.list_only || opt.failed_only || opt.slowest || opt.timeout_ms != -2)) {
		fprintf(stderr, "pomar: --run, --failed, --slowest, -v, --list and --timeout are for pomar test\n");
		return 2;
	}
	if (opt.timeout_ms == -2) opt.timeout_ms = 10000;
	if (opt.is_test && opt.web) { fprintf(stderr, "pomar: pomar test does not run for --target web\n"); return 2; }
	if (opt.ntest_paths > 1) {
		code = run_test_paths(&opt, argc, argv);
		if (code >= 0) return code;
	}
	/* --failed: nothing recorded for this path, so nothing is built */
	char test_target[PATH_MAX] = "";
	StrList failed_before = {0};
	const char *test_path = opt.file;
	if (opt.is_test && !real_path(opt.file, test_target)) test_target[0] = 0;
	if (opt.failed_only && test_target[0]) {
		load_failed_tests(test_target, &failed_before);
		if (!failed_before.n) return no_failed_tests(&opt, test_path);
	}

	test_build = opt.is_test;
	check_only = opt.is_check;
	parse_lazy_std = !opt.is_test;   /* std function bodies are parsed when first used; a test build checks every std body */
	/* the phase timings: on a terminal, never in a pipe; for pomar test the report is the output. --time and --quiet decide */
	if (timing < 0) timing = opt.is_test ? 0 : isatty(2);
	if (opt.npre && !opt.web) { fprintf(stderr, "pomar: --preload is for --target web\n"); return 2; }
	const Target *cross = NULL;
	code = pick_target(&opt, &cross);
	if (code) return code;
	if (opt.archive && opt.shared) { fprintf(stderr, "pomar: choose either --shared or --archive\n"); return 2; }
	if ((opt.shared || opt.archive) && (opt.is_run || opt.is_test)) {
		fprintf(stderr, "pomar: %s is for pomar build: a library does not run on its own\n", opt.shared ? "--shared" : "--archive");
		return 2;
	}
	if (opt.archive && opt.wasm) { fprintf(stderr, "pomar: --archive is for native targets, not wasm\n"); return 2; }
	if (opt.shared && (opt.wasm || (strcmp(target_os, "linux") && strcmp(target_os, "android") && strcmp(target_os, "macos")))) {
		fprintf(stderr, "pomar: --shared builds for Linux, Android and macOS so far, not for %s\n", opt.wasm ? "wasm" : target_os); return 2;
	}
	build_shared = opt.shared;
	build_archive = opt.archive;
	lib_build = opt.shared || opt.archive;
	if (lib_build) check_need_main = 0;
	char project_name[PATH_MAX] = "";
	StrList test_mods = {0};
	const char *test_root = NULL;
	if (find_root_file(&opt, project_name, sizeof project_name, &test_mods, &test_root)) return 1;

	double t0 = now_ms();
#ifdef POMAR_TRACY
	int tracy = 1;   /* make tracy: the zones are always on, and go to Tracy */
#else
	int tracy = 0;
#endif
	if (opt.time_trace || tracy) zones_start(opt.time_trace);
	ZONE("pomar", xfmt("%s %s", opt.cmd, opt.file));
	types_init();
	char *root_dir = test_root ? xstrdup(test_root) : dir_of(opt.file);
	int fix_failed = opt.fix && fix_sources(opt.file, root_dir, &test_mods, root_dir);
	int bad = front_end(opt.file, root_dir, &test_mods, opt.is_test, opt.wasm && !opt.is_check);
	diag_summary();
	/* a parse error stops before checking, and a checking error hides warnings: a short list is no all-clear */
	if (bad && n_errors_shown && (opt.is_check || opt.is_test))
		fprintf(stderr, "pomar: errors stop the checks, so not every warning is shown: fix the errors and %s again\n", opt.cmd);
	watch_send();
	if (bad) return no_tests_found && test_counts ? 3 : 1;
	if (opt.deny_warnings && n_warnings) {
		fprintf(stderr, "pomar: %d warning%s, and --deny-warnings makes a warning fail\n", n_warnings, n_warnings == 1 ? "" : "s");
		return 1;
	}
	warn_unasked_flags();
	if (n_errors) return 1;
	char **test_ids = NULL, **test_names = NULL, **all_ids = NULL;
	u32 n_all = test_decls.n;
	if (opt.is_test) {
		name_tests(&test_ids, &test_names);
		all_ids = xcalloc(sizeof(char *) * (n_all + 1));
		memcpy(all_ids, test_ids, sizeof(char *) * n_all);
		if (opt.failed_only) {
			keep_tests(test_ids, test_names, &failed_before, NULL);
			if (!test_decls.n) return no_failed_tests(&opt, test_path);
		}
		if (opt.list_only) { for (u32 k = 0; k < test_decls.n; k++) puts(test_ids[k]); return 0; }
		/* --run: the other tests are not built, so what only they call is pruned too */
		if (opt.run_filter) keep_tests(test_ids, test_names, NULL, opt.run_filter);
		if (opt.failed_only && !test_decls.n) return no_failed_tests(&opt, test_path);
	}
	zone_counts_front();
	TestRuns runs = {0};
	if (opt.run_filter && !test_decls.n && !opt.out && !opt.emit_c) return report_tests(0, 0, &runs, opt.slowest);
	if (opt.is_check) {
		if (timing) fprintf(stderr, "pomar: total %.1f ms (%u lines, %u modules)\n", now_ms() - t0, total_lines(), mods.n);
		return fix_failed;
	}

	Build b;
	memset(&b, 0, sizeof b);
	if (name_output(&opt, project_name, &b)) return 1;
	u32 lines = timing ? total_lines() : 0;   /* counted while the text is here: generate gives it back */
	if (setup_toolchain(&opt, cross, &b)) return 1;
	/* the C files compile in child processes while this process generates the program */
	if (start_c(&opt, cross, &b)) { wait_c_sources(&b.tc, &b.csrc, 1); return 1; }
	if (generate(&opt, &b)) { wait_c_sources(&b.tc, &b.csrc, 1); remove_build_files(&opt, &b); return 1; }
	if (wait_c_sources(&b.tc, &b.csrc, 0) || prepare_link(&opt, cross, &b)) { remove_build_files(&opt, &b); return 1; }
	if (!opt.wasm && gen_free_modules) free_compiler_tables();
	int rc = compile_and_link(&opt, cross, &b);
	if (timing) fprintf(stderr, "pomar: total %.1f ms (%u lines, %u modules%s)\n", now_ms() - t0, lines, mods.n,
		opt.release ? ", release" : b.via_c && !opt.wasm ? ", via C" : "");
	zones_finish();   /* the build is over: a run or the tests are not part of it */
	remove_build_files(&opt, &b);   /* also after a failure: no x.exe.0.o left beside the output */
	if (rc != 0) {
		if (opt.is_run || (opt.is_test && !opt.out)) remove_exe(b.exe, b.dsym);
		fprintf(stderr, "pomar: %s failed:\n  %s\n", b.via_c ? "the C compile or link" : "link", b.cmdline);
		return 1;
	}

	StrList js_files = {0};
	if (opt.wasm) js_sources(&js_files);
	if (opt.wasm && !opt.web && write_wasm_libs(b.exe, &js_files)) {
		if (opt.is_run || (opt.is_test && !opt.out)) remove_exe(b.exe, b.dsym);
		return 1;
	}
	if (opt.web) {
		char title[512];
		web_title(opt.file, b.webname, title, sizeof title);
		if (write_web(b.webdir, b.webname, title, &js_files, opt.preloads, opt.npre)) return 1;
		/* a browser does not load the .wasm of a file:// page */
#ifdef _WIN32
		const char *python = "py";   /* the launcher python.org installs; python3 is often only the Store's stub */
#else
		const char *python = "python3";
#endif
		if (!opt.quiet) printf("built %s/index.html; serve the folder and open it, e.g. %s -m http.server -d %s\n", b.webdir, python, quoted("%s", b.webdir));
		return 0;
	}
	if (opt.is_test) {
		code = run_tests(b.exe, opt.wasm, cross, test_ids, test_names, test_decls.n, opt.verbose, opt.timeout_ms, &runs);
		if (!opt.out) remove_exe(b.exe, b.dsym);
		if (code) return code;
		u32 failed = 0;
		for (u32 k = 0; k < runs.n; k++) failed += runs.v[k].failed;
		if (test_target[0]) save_failed_tests(test_target, &runs, all_ids, n_all);
		return report_tests(runs.n - failed, failed, &runs, opt.slowest);
	}
	if (opt.is_run) return run_program(&opt, cross, &b, argc, argv);
	return 0;
}
