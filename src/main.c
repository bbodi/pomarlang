/* The driver: load the modules a program imports, check them, generate code, link. */
#include "load.h"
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
#ifdef _WIN32
/* children are CreateProcess handles and the shell is cmd.exe: no fork, signals or glob */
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
typedef pid_t Proc;
#define NO_PROC ((pid_t)-1)
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

int fmt_main(int argc, char **argv);
int api_main(int argc, char **argv);
int gen_program(const char *base, int emit_c, int threads, char *objs, size_t cap);
extern int gen_release, gen_unchecked;
extern int gen_trace, gen_shadow, gen_trace_slots;
extern int gen_arch, gen_os, gen_dwarf;

static char exe_dir[4096];
/* snprintf into a fixed buffer, false when it did not fit: a cut path or command points somewhere else */
#define FITS(buf, cap, ...) (snprintf(buf, cap, __VA_ARGS__) < (int)(cap))
static int too_long(const char *s) { fprintf(stderr, "pomar: path too long: %.200s...\n", s); return 1; }

typedef struct { char **v; u32 n, cap; } StrList;
static void list_push(StrList *l, const char *s) {
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 16; l->v = xrealloc(l->v, l->cap * sizeof *l->v); }
	l->v[l->n++] = xstrdup(s);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* the quote around a path in a shell command: cmd.exe knows only double quotes */
#ifdef _WIN32
#define Q "\""
static void slashes(char *p) { for (; *p; p++) if (*p == '\\') *p = '/'; }
#else
#define Q "'"
#endif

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
	return "/tmp";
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

/* the OS the program is built for: picks #library names and only = platforms */
static const char *target_os;

/* a built program, and the .dSYM dsymutil wrote beside it */
static void remove_exe(const char *exe, int dsym) {
	remove(exe);
	if (!dsym) return;
	char cmd[PATH_MAX + 32];
	snprintf(cmd, sizeof cmd, "rm -rf '%s.dSYM'", exe);
	if (system(cmd) != 0) {}
}

/* The C compiler and linker, and how it spells things. */
typedef struct { char cc[512]; int msvc; char ld[64]; } Toolchain;

static Toolchain toolchain(const char *name) {
	Toolchain t; memset(&t, 0, sizeof t);
#ifdef _WIN32
	const char *dflt = "cl";
#else
	const char *dflt = "cc";
#endif
	snprintf(t.cc, sizeof t.cc, "%s", name && *name ? name : dflt);
	const char *base = strrchr(t.cc, '/'); base = base ? base + 1 : t.cc;
	t.msvc = !strcmp(base, "cl") || !strcmp(base, "cl.exe");
#ifndef _WIN32
	/* the fastest linker on PATH; mold, then lld, else the compiler's default.
	   Both link ELF only, so a macOS program keeps the system ld64. */
	if (!t.msvc && strcmp(target_os, "macos") && !getenv("POMAR_NO_FAST_LD")) {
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
#endif
	return t;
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

/* ~/.cache/pomar/c (%LOCALAPPDATA%/pomar/c on Windows), where compiled C objects are kept */
static void c_cache_dir(char *cache, size_t cap) {
#ifdef _WIN32
	const char *local = getenv("LOCALAPPDATA");
	snprintf(cache, cap, "%s/pomar", local && *local ? local : tmp_dir());
	slashes(cache);
#else
	const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (xdg && *xdg) snprintf(cache, cap, "%s/pomar", xdg);
	else snprintf(cache, cap, "%s/.cache/pomar", home ? home : "/tmp");
#endif
	mkdir(cache, 0755);
	strncat(cache, "/c", cap - strlen(cache) - 1);
	mkdir(cache, 0755);
}

static void phase_begin(const char *name);
static void phase_end(const char *tail);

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
	if (!FITS(obj, cap, "%s/rt-%016llx.o", cache, (unsigned long long)h)) return too_long(cache);
	struct stat sb;
	if (stat(obj, &sb) == 0) return 0;
	char cmd[16384], tmp[PATH_MAX + 16];
	/* the temp name carries the pid: two builds of the same source at once (test jobs in parallel) must not share it */
	snprintf(tmp, sizeof tmp, "%s.%d.tmp", obj, (int)getpid());
	if (!FITS(cmd, sizeof cmd, "%s -c%s " Q "%s" Q " -o " Q "%s" Q, tc->cc, flags, src, tmp)) return too_long(obj);
	phase_begin("runtime");
	int rc = system(cmd) != 0 || move_file(tmp, obj);
	phase_end("");
	if (rc) { fprintf(stderr, "pomar: compiling the runtime failed:\n  %s\n", cmd); return 1; }
	return 0;
}

/* compile every #c_source in parallel; appends the objects to objs */
/* The headers a C file includes with "...", found beside the file or in its include folders, hashed
   into h with the ones they include: a cached object is stale when a header changes. Each header's
   hash is kept for the build, so a library of many files reads its headers once. */
typedef struct { char *path; u64 h; } HeaderHash;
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
						if (j < header_hashes.n) { h = fnv64(&header_hashes.v[j].h, 8, h); break; }
						u32 n; char *t = read_file(path, &n);
						if (!t) continue;
						HeaderHash hh = {xstrdup(path), 0};
						vpush(header_hashes, hh);   /* a header that includes itself stops here */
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
	char *line = xcalloc(cap); size_t k = 0;
	for (int i = 0; av[i]; i++) {
		const char *a = av[i];
		if (i) line[k++] = ' ';
		if (*a && !strpbrk(a, " \t\"")) { k += (size_t)sprintf(line + k, "%s", a); continue; }
		line[k++] = '"';
		for (size_t bs = 0;; a++) {
			if (*a == '\\') { bs++; continue; }
			size_t rep = *a == '"' || !*a ? bs * 2 : bs;   /* backslashes before a quote or the end are doubled */
			for (size_t b = 0; b < rep; b++) line[k++] = '\\';
			bs = 0;
			if (!*a) break;
			if (*a == '"') line[k++] = '\\';
			line[k++] = *a;
		}
		line[k++] = '"';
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

/* runs cmd in the shell, without waiting */
static Proc spawn_shell(const char *cmd) {
#ifdef _WIN32
	const char *comspec = getenv("COMSPEC");
	char *line = xfmt("\"%s\" /s /c \"%s\"", comspec && *comspec ? comspec : "cmd.exe", cmd);
	Proc p = win_spawn(line, NULL);
	free(line);
	return p;
#else
	pid_t pid = fork();
	if (pid == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
	return pid;
#endif
}

/* waits for the child; false when there was none to wait for */
static int wait_proc(Proc p, Ended *e) {
	memset(e, 0, sizeof *e);
	if (p == NO_PROC) return 0;
#ifdef _WIN32
	WaitForSingleObject(p, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(p, &code);
	CloseHandle(p);
	e->exited = code < 0xC0000000u;   /* an NTSTATUS: the program crashed */
	e->code = (int)code; e->sig = e->exited ? 0 : (int)code;
#else
	int st = 0;
	while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
	e->exited = WIFEXITED(st);
	e->code = e->exited ? WEXITSTATUS(st) : -1;
	e->sig = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
#endif
	return 1;
}
/* a finished child that did what it was asked */
static int ended_ok(Ended *e) { return e->exited && e->code == 0; }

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
static u32 glob_files(const char *pattern, StrList *out) {
	u32 start = out->n;
#ifdef _WIN32
	/* a drive or root keeps its place in front of the first part */
	const char *rest = pattern; char dir[PATH_MAX] = "";
	if (rest[0] == '/') { strcpy(dir, "/"); rest++; }
	else if (rest[0] && rest[1] == ':' && rest[2] == '/') { snprintf(dir, sizeof dir, "%.2s", rest); rest += 3; }
	win_glob(dir, rest, out);
	qsort(out->v + start, out->n - start, sizeof *out->v, cmp_str);
#else
	glob_t g;
	if (glob(pattern, 0, NULL, &g) != 0) return 0;
	for (size_t f = 0; f < g.gl_pathc; f++) list_push(out, g.gl_pathv[f]);
	globfree(&g);
#endif
	return out->n - start;
}

static int build_c_sources(Toolchain *tc, int wasm, int release, char *objs, size_t cap) {
	char cache[PATH_MAX]; c_cache_dir(cache, sizeof cache);
	char *cmds[256], *tmps[256], *outs[256]; int ncmd = 0;
	for (u32 mi = 0; mi < mods.n; mi++) {
		u32 root = mods.v[mi].root;
		char *mdir = dir_of(mods.v[mi].path);
		for (u32 i = 0; i < NB(root); i++) {
			u32 d = extra.v[NA(root) + i];
			if (NK(d) != N_LIBRARY || NX(d) != 2) continue;
			const char *only = NULL;
			char flags[4096] = "";
			char *idirs[32]; int nid = 0;
			u32 rec = NB(d), n = extra.v[rec];
			for (u32 k = 0; k < n; k++) {
				const char *key = str_of(extra.v[rec + 1 + 2 * k]), *val = str_of(extra.v[rec + 2 + 2 * k]);
				size_t l = strlen(flags);
				if (!strcmp(key, "only")) only = val;
				else if (!strcmp(key, "include")) {
					snprintf(flags + l, sizeof flags - l, tc->msvc ? " /I%s/%s" : " -I%s/%s", mdir, val);
					if (nid < 32) idirs[nid++] = xfmt("%s/%s", mdir, val);
				}
				else if (!strcmp(key, "define")) snprintf(flags + l, sizeof flags - l, tc->msvc ? " /D%s" : " -D%s", val);
			}
			if (only && strcmp(only, target_os)) continue;
			/* a section per function, so the link drops what the program never calls */
			if (!wasm) { size_t l = strlen(flags); snprintf(flags + l, sizeof flags - l, "%s", tc->msvc ? " /Gy" : " -ffunction-sections -fdata-sections"); }
			char pattern[PATH_MAX];
			snprintf(pattern, sizeof pattern, "%s/%s", mdir, str_of(NA(d)));
			StrList files = {0};
			if (!glob_files(pattern, &files)) { error_at(NT(d), "no C file matches %s", pattern); continue; }
			for (u32 f = 0; f < files.n; f++) {
				const char *cfile = files.v[f];
				u32 len; char *src = read_file(cfile, &len);
				if (!src) { error_at(NT(d), "cannot read %s", cfile); continue; }
				/* the object depends on the source, the flags, the compiler and the mode */
				const char *mode = wasm ? "wasm" : release ? "release" : "debug";
				u64 h = fnv64(src, len, 1469598103934665603ull);
				h = fnv64(flags, strlen(flags), h); h = fnv64(tc->cc, strlen(tc->cc), h); h = fnv64(mode, strlen(mode), h);
				h = fnv64(cfile, strlen(cfile), h);
				char *fdir = dir_of(cfile);
				h = hash_includes(src, len, fdir, idirs, nid, h, 0);
				free(fdir); free(src);
				char obj[PATH_MAX];
				if (!FITS(obj, sizeof obj, "%s/%016llx.o", cache, (unsigned long long)h)) { error_at(NT(d), "path too long: %s", cache); continue; }
				size_t l = strlen(objs);
				snprintf(objs + l, cap - l, " %s", obj);
				struct stat sb;
				if (stat(obj, &sb) == 0) continue;  /* cached */
				/* compiled under a temp name, moved into place once whole */
				char cmd[16384], tmp[PATH_MAX + 16];
				snprintf(tmp, sizeof tmp, "%s.%d.tmp", obj, (int)getpid());
				if (wasm)
					snprintf(cmd, sizeof cmd, "clang --target=wasm32 -O2 -w -ffreestanding -nostdlibinc -I%s/../rt/wasm/include%s -c " Q "%s" Q " -o " Q "%s" Q,
						exe_dir, flags, cfile, tmp);
				else if (tc->msvc)
					snprintf(cmd, sizeof cmd, "%s /nologo /std:clatest /D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_DEPRECATE /c %s%s " Q "%s" Q " /Fo" Q "%s" Q, tc->cc, release ? "/O2" : "/Od /Z7", flags, cfile, tmp);
				else
					snprintf(cmd, sizeof cmd, "%s -c %s -w%s " Q "%s" Q " -o " Q "%s" Q, tc->cc, release ? "-O2" : "-O0 -g", flags, cfile, tmp);
				if (ncmd < 256) { cmds[ncmd] = xstrdup(cmd); tmps[ncmd] = xstrdup(tmp); outs[ncmd] = xstrdup(obj); ncmd++; }
			}
			for (u32 f = 0; f < files.n; f++) free(files.v[f]);
			free(files.v);
			for (int k = 0; k < nid; k++) free(idirs[k]);
		}
		free(mdir);
	}
	if (n_errors) return 1;
	if (!ncmd) return 0;   /* every object cached */
	/* one process per file, all at once */
	phase_begin("C sources");
	Proc procs[256];
	for (int i = 0; i < ncmd; i++) procs[i] = spawn_shell(cmds[i]);
	int failed = 0;
	for (int i = 0; i < ncmd; i++) {
		Ended e;
		wait_proc(procs[i], &e);
		if (!ended_ok(&e) || move_file(tmps[i], outs[i])) { phase_break(); fprintf(stderr, "pomar: compiling C failed:\n  %s\n", cmds[i]); failed = 1; }
	}
	phase_end("");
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
	if (!FITS(src, sizeof src, "%s/../rt/wasm/core.mjs", exe_dir)) return too_long(exe_dir);
	char *core = read_file(src, &n1);
	if (!FITS(src, sizeof src, "%s/../rt/wasm/web.mjs", exe_dir)) return too_long(exe_dir);
	char *web = read_file(src, &n2);
	if (!core || !web) { fprintf(stderr, "pomar: cannot read the web runtime in %s/../rt/wasm\n", exe_dir); return 1; }
	char *js = xrealloc(NULL, (size_t)n1 + n2 + 1);
	memcpy(js, core, n1); memcpy(js + n1, web, n2);
	snprintf(dst, sizeof dst, "%s/pomar.js", outdir);
	if (write_all(dst, js, (size_t)n1 + n2)) return 1;
	/* libs.js, and every relative module it imports */
	if (!FITS(src, sizeof src, "%s/../rt/wasm/libs.js", exe_dir)) return too_long(exe_dir);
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
		if (!FITS(src, sizeof src, "%s/../rt/wasm/%s", exe_dir, mod + 2)) return too_long(exe_dir);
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
			if (nul >= 0) dup2(nul, 0);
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

/* Runs each test in a process of its own, output captured. Go-style report; returns the exit code. */
static int run_tests(const char *exe, int wasm, const Target *cross, char **ids, char **names, u32 n, const char *filter, int verbose, long timeout_ms) {
	u32 passed = 0, failed = 0;
#ifndef _WIN32
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_handler = test_alarm; sa.sa_flags = SA_RESTART;
	sigaction(SIGALRM, &sa, NULL);
#endif
	for (u32 t = 0; t < n; t++) {
		if (filter && !strstr(ids[t], filter)) continue;
		/* the test's output, read back once it has ended */
		char tmpl[PATH_MAX];
#ifdef _WIN32
		snprintf(tmpl, sizeof tmpl, "%s/pomar-testout-%d-%u", tmp_dir(), (int)getpid(), t);
#else
		snprintf(tmpl, sizeof tmpl, "%s/pomar-testout-XXXXXX", tmp_dir());
		int fd = mkstemp(tmpl);
		if (fd < 0) { perror("pomar: mkstemp"); return 1; }
		close(fd);
#endif
		char *av[3] = {(char *)exe, ids[t], NULL};
		fflush(stdout);
		double t0 = now_ms();
		Proc pid = spawn_program(av, wasm, cross, tmpl);
		if (pid == NO_PROC) { remove(tmpl); return 1; }
		Ended status;
		wait_test(pid, timeout_ms, &status);
		double secs = (now_ms() - t0) / 1000.0;
		u32 len; char *out = read_file(tmpl, &len);
		if (!out) out = xcalloc(1);
		remove(tmpl);
		int ok = ended_ok(&status);
		if (ok) { passed++; printf("ok    %s\n", names[t]); }
		else if (test_timed_out) {
			failed++;
			if (timeout_ms % 1000) printf("FAIL  %s  (timeout %ldms)\n", names[t], timeout_ms);
			else printf("FAIL  %s  (timeout %lds)\n", names[t], timeout_ms / 1000);
		}
		else { failed++; printf("FAIL  %s  (%.2fs)\n", names[t], secs); }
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
	if (test_counts) { fflush(stdout); fprintf(test_counts, "%u %u\n", passed, failed); fclose(test_counts); test_counts = NULL; }
	else printf("%u passed, %u failed\n", passed, failed);
	return failed ? 1 : 0;
}


#ifdef _WIN32
static double now_ms(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart * 1000.0 / (double)f.QuadPart; }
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
	if (!timing) return;
	fprintf(stderr, "pomar: %s", name);
	phase_open = 1;
}
static void phase_end(const char *tail) {
	double ms = now_ms() - phase_t0;
	if (!timing) return;
	if (!phase_open) fprintf(stderr, "pomar: %s", phase_name);
	fprintf(stderr, " %.1f ms%s\n", ms, tail);
	phase_open = 0;
}

/* the front end: load the program, order its modules, check it; 0, or 1 after errors */
static int front_end(const char *file, const char *root_dir, StrList *test_mods, int is_testcmd, int wasm_ffi) {
	phase_begin("parse");
	if (load_root(file)) return 1;
	for (u32 i = 1; i < test_mods->n; i++) load_module(test_mods->v[i], NULL, NONE, NONE);
	test_load = 0;
	load_prelude();
	load_imports(root_dir);
	phase_end("");
	if (n_errors > n_repaired) return 1;   /* a repaired parse error still lets the checker report the rest */
	if (is_testcmd) {
		int any = 0;
		for (u32 m = 0; m < mods.n; m++) any |= mods.v[m].is_test;
		if (!any) { load_fail("no _test.pmr file for %s", file); return 1; }
	}
	if (load_order()) return 1;
	phase_begin("check");
	check_program();
	if (wasm_ffi && !n_errors) check_wasm_ffi();
	phase_end("");
	return n_errors != 0;
}

/* what POMAR_CHECK_TWICE compares: the sizes of the tables, a hash of their contents, the diagnostics */
typedef struct { u32 n[10]; u64 h[4]; char *diags; } Snapshot;
static u64 h64(u64 h, u64 x) { h ^= x; h *= 1099511628211ull; return h; }
static Snapshot snapshot(void) {
	Snapshot s = {{toks.n, nums.n, nodes.n, extra.n, types.n, tfields.n, decls.n, sigs.n, mods.n, fn_order.n}, {0}, NULL};
	u64 h = 1469598103934665603ull;
	for (u32 i = 0; i < nodes.n; i++) { h = h64(h, node_type[i]); h = h64(h, node_ref[i]); h = h64(h, node_conv[i]); h = h64(h, node_cfl[i]); h = h64(h, node_aux[i]); }
	s.h[0] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < types.n; i++) { Type *t = &types.v[i]; h = h64(h, t->kind); h = h64(h, t->flags); h = h64(h, t->count); h = h64(h, t->size);
		h = h64(h, t->align); h = h64(h, t->a); h = h64(h, t->b); h = h64(h, t->fields); h = h64(h, t->decl); h = h64(h, t->name); h = h64(h, t->tag); h = h64(h, t->targs); }
	s.h[1] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < decls.n; i++) { Decl *d = &decls.v[i]; h = h64(h, d->kind); h = h64(h, d->flags); h = h64(h, d->mod); h = h64(h, d->name);
		h = h64(h, d->node); h = h64(h, d->type); h = h64(h, d->aux); h = h64(h, d->aux2); h = h64(h, d->tok); }
	s.h[2] = h; h = 1469598103934665603ull;
	for (u32 i = 0; i < nodes.n; i++) { Node *n = &nodes.v[i]; h = h64(h, n->kind); h = h64(h, n->flags); h = h64(h, n->aux); h = h64(h, n->tok); h = h64(h, n->a); h = h64(h, n->b); }
	for (u32 i = 0; i < extra.n; i++) h = h64(h, extra.v[i]);
	s.h[3] = h;
	size_t len = 1;
	for (u32 i = 0; i < diags.n; i++) len += strlen(diags.v[i].msg) + 48;
	s.diags = xcalloc(len);
	for (u32 i = 0, o = 0; i < diags.n; i++) o += (u32)sprintf(s.diags + o, "%u %u %u %u %s\n", diags.v[i].kind, diags.v[i].file, diags.v[i].off, diags.v[i].len, diags.v[i].msg);
	return s;
}
static const char *snapshot_diff(Snapshot *a, Snapshot *b) {
	static const char *names[] = {"tokens", "numbers", "nodes", "extra", "types", "fields", "decls", "signatures", "modules", "functions"};
	static const char *hnames[] = {"node tables", "types", "decls", "nodes"};
	for (int i = 0; i < 10; i++) if (a->n[i] != b->n[i]) return names[i];
	for (int i = 0; i < 4; i++) if (a->h[i] != b->h[i]) return hnames[i];
	if (strcmp(a->diags, b->diags)) return "diagnostics";
	return NULL;
}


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
	l->v = xrealloc(l->v, sizeof(char *) * (l->n + 1)); l->v[l->n++] = xstrdup(p);
}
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
			paths.n = 0; nfiles = got.n;
			for (u32 i = 0; i < got.n; i++) { watch_add(&paths, got.v[i]); watch_add(&paths, dir_of(got.v[i])); }
		}
		/* a file target's folder catches a save by rename; a folder target is watched itself */
		struct stat ts;
		watch_add(&paths, target);
		if (stat(target, &ts) || !S_ISDIR(ts.st_mode)) watch_add(&paths, dir_of(target));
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

static void usage(void) {
	fprintf(stderr,
		"usage: pomar build file.pmr|dir [-o out] [--release] [--unchecked] [--stack-trace|--no-stack-trace] [--cc[=compiler]] [--emit-c] [--target name] [--preload path] [--flag name] [--quiet]\n"
		"         --release      tinygen's C through the C compiler at -O2\n"
		"         --unchecked    integer + - * wrap and u8(x) truncates instead of panicking\n"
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
		"       pomar test dir|file.pmr ... [--run substr] [-v] [--list] [--timeout 10s] [build flags]   run the test_ fns of the _test files\n"
		"         several paths  each is built and run on its own; one summary at the end\n"
		"         --timeout d    a test running longer is killed and fails (default 10s; ms, s or m; 0 is no limit)\n"
		"       pomar check file.pmr|dir [--os linux|macos|windows|wasm] [--watch]   --os checks the files of another OS\n"
		"         --watch        check again whenever a loaded file or its folder changes; Ctrl-C ends it\n"
		"       pomar fmt [--check] [file.pmr|dir ...]   format in place (default: .); --stdin formats standard input\n"
		"       pomar api module|dir [name] [--all] [--os name]   the pub declarations, signatures and doc summaries; with name, its whole doc\n");
	exit(2);
}

int main(int argc, char **argv) {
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
	if (counts_file) { test_counts = fopen(counts_file, "w"); SetEnvironmentVariableA("POMAR_TEST_COUNTS", NULL); }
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

	if (argc >= 2 && !strcmp(argv[1], "fmt")) return fmt_main(argc - 2, argv + 2);
	if (argc >= 2 && !strcmp(argv[1], "api")) return api_main(argc - 2, argv + 2);
	if (argc < 3) usage();
	const char *cmd = argv[1];
	const char *file = argv[2];
	char project_name[PATH_MAX] = "";
	const char *out = NULL;
	int emit_c = 0, run_args = argc, wasm = 0, web = 0, release = 0, unchecked = 0, use_cc = 0, jobs = 0, trace = -1;
	char **preloads = xcalloc(sizeof(char *) * (size_t)argc); int npre = 0;
	const char *os_flag = NULL;
	const char *cc_name = getenv("CC");
	const Target *tgt = NULL;
	const char *run_filter = NULL;
	int verbose = 0, list_only = 0, watch = 0;
	long timeout_ms = -2;   /* -2: not given */
	int cc_given = 0;  /* --cc=name: used for a --target build too, instead of zig cc */
	char **test_paths = xcalloc(sizeof(char *) * (size_t)argc); int ntest_paths = 0;
	char *is_test_path = xcalloc((size_t)argc);   /* by argv index: a child of pomar test gets the rest of the arguments */
	test_paths[ntest_paths++] = (char *)file;
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "--emit-c")) emit_c = 1;
		else if (!strcmp(argv[i], "--time")) timing = 1;
		else if (!strcmp(argv[i], "--quiet")) timing = 0;
		else if (!strcmp(argv[i], "--release")) release = 1;
		else if (!strcmp(argv[i], "--unchecked")) unchecked = 1;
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
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
			timeout_ms = parse_duration_ms(argv[++i]);
			if (timeout_ms < 0) { fprintf(stderr, "pomar: --timeout takes a duration like 30s, 500ms or 2m\n"); return 2; }
		}
		else if (!strcmp(argv[i], "--list")) list_only = 1;
		else if (!strcmp(argv[i], "--watch")) watch = 1;
		else if (!strcmp(argv[i], "--")) { run_args = i + 1; break; }
		else if (!strcmp(cmd, "test") && argv[i][0] != '-') { test_paths[ntest_paths++] = argv[i]; is_test_path[i] = 1; }
		else usage();
	}
#ifdef _WIN32
	for (int i = 2; i < run_args; i++) if (argv[i][0] != '-') slashes(argv[i]);   /* paths as cmd.exe spells them */
#endif
	int is_run = !strcmp(cmd, "run"), is_check = !strcmp(cmd, "check"), is_testcmd = !strcmp(cmd, "test");
	if (!is_run && !is_check && !is_testcmd && strcmp(cmd, "build")) usage();
	if (watch && !is_check) { fprintf(stderr, "pomar: --watch is for pomar check\n"); return 2; }
	if (watch && getenv("POMAR_CHECK_TWICE")) { fprintf(stderr, "pomar: --watch and POMAR_CHECK_TWICE do not go together\n"); return 2; }
	if (watch) watch_loop(file, argc, argv);
	if (!is_testcmd && (run_filter || verbose || list_only || timeout_ms != -2)) { fprintf(stderr, "pomar: --run, -v, --list and --timeout are for pomar test\n"); return 2; }
	if (timeout_ms == -2) timeout_ms = 10000;
	if (is_testcmd && web) { fprintf(stderr, "pomar: pomar test does not run for --target web\n"); return 2; }
	if (ntest_paths > 1) {
		/* one child per path; a child that sends no counts and fails did not build, and its errors are on stderr */
		u32 passed = 0, failed = 0, broken = 0;
		for (int k = 0; k < ntest_paths; k++) {
			fflush(stdout); fflush(stderr);
			char buf[64] = "";
			Ended st;
#ifdef _WIN32
			/* pomar runs itself for the one path, the counts coming back through a file */
			char counts[PATH_MAX]; snprintf(counts, sizeof counts, "%s/pomar-counts-%d-%d", tmp_dir(), (int)getpid(), k);
			SetEnvironmentVariableA("POMAR_TEST_COUNTS", counts);
			char **av = xcalloc(sizeof(char *) * (size_t)(argc + 1)); int j = 0;
			av[j++] = exe_path; av[j++] = argv[1]; av[j++] = test_paths[k];
			for (int i = 3; i < argc; i++) if (!is_test_path[i]) av[j++] = argv[i];
			char *line = win_cmdline(av);
			Proc pid = win_spawn(line, NULL);
			free(line); free(av);
			if (pid == NO_PROC) { fprintf(stderr, "pomar: cannot start %s\n", exe_path); return 1; }
			wait_proc(pid, &st);
			u32 n; char *text = read_file(counts, &n);
			if (text) snprintf(buf, sizeof buf, "%s", text);
			remove(counts);
#else
			int fds[2];
			if (pipe(fds)) { perror("pomar: pipe"); return 1; }
			pid_t pid = fork();
			if (pid < 0) { perror("pomar: fork"); return 1; }
			if (pid == 0) { close(fds[0]); test_counts = fdopen(fds[1], "w"); file = test_paths[k]; break; }
			close(fds[1]);
			ssize_t got = 0, r;
			while (got < (ssize_t)sizeof buf - 1 && (r = read(fds[0], buf + got, sizeof buf - 1 - (size_t)got)) > 0) got += r;
			close(fds[0]);
			wait_proc(pid, &st);
#endif
			unsigned p = 0, f = 0;
			if (sscanf(buf, "%u %u", &p, &f) == 2) { passed += p; failed += f; }
			else if (!ended_ok(&st)) { broken++; printf("FAIL  %s  (does not build)\n", test_paths[k]); }
		}
		if (!test_counts) {
			if (list_only) return broken ? 1 : 0;
			if (broken) printf("%u passed, %u failed, %u did not build\n", passed, failed, broken);
			else printf("%u passed, %u failed\n", passed, failed);
			return failed || broken ? 1 : 0;
		}
	}
	test_build = is_testcmd;
	parse_lazy_std = !is_testcmd;   /* std function bodies are parsed when first used; a test build checks every std body */
	/* the phase timings: on a terminal, never in a pipe; for pomar test the report is the output. --time and --quiet decide */
	if (timing < 0) timing = is_testcmd ? 0 : isatty(2);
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
#ifdef _WIN32
	else gen_dwarf = !toolchain(cc_name).msvc;   /* gcc's ld and the runtime's unwinder read DWARF, like zig's lld */
#endif
	if (os_flag) {
		if (!is_check) { fprintf(stderr, "pomar: --os is for pomar check: a build is for its --target\n"); return 2; }
		if (strcmp(os_flag, "linux") && strcmp(os_flag, "macos") && strcmp(os_flag, "windows") && strcmp(os_flag, "wasm")) {
			fprintf(stderr, "pomar: --os takes linux, macos, windows or wasm\n"); return 2;
		}
		files_os = os_flag;
	} else files_os = wasm ? "wasm" : target_os;
	build_release = release; build_wasm = wasm;
	build_arch = (cross ? cross->arch : tyg_host_target().arch) == TYG_ARCH_ARM64 ? "arm64" : "x64";
	struct stat sb;
	StrList test_mods = {0};
	const char *test_root = NULL;
	if (stat(file, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		/* a directory: the output is named after it, like go build */
		char real[PATH_MAX];
		if (!real_path(file, real)) snprintf(real, sizeof real, "%s", file);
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
	/* POMAR_CHECK_TWICE=1 pomar check: the front end runs, starts over and runs again in this process,
	   and the two runs must agree; the test that the library's reset leaves nothing behind */
	int twice = is_check && getenv("POMAR_CHECK_TWICE");
	if (twice) diag_collect = 1;
	int bad = front_end(file, root_dir, &test_mods, is_testcmd, wasm && !is_check);
	if (twice) {
		Snapshot a = snapshot();
		check_reset(); types_reset(); parse_reset(); lex_reset(); load_reset(); diag_reset();
		int t = timing; timing = 0;   /* the second run's phases are not reported */
		bad = front_end(file, root_dir, &test_mods, is_testcmd, 0);
		timing = t;
		Snapshot b = snapshot();
		for (u32 i = 0; i < diags.n; i++) diag_print(&diags.v[i]);
		diag_collect = 0;
		const char *what = snapshot_diff(&a, &b);
		if (what) { fprintf(stderr, "pomar: POMAR_CHECK_TWICE: the second run differs in %s\n", what); return 3; }
	}
	watch_send();
	if (bad) return 1;
	for (u32 i = 0; i < n_build_flags && !n_errors; i++) {
		StrId f = intern(build_flags[i], (u32)strlen(build_flags[i]));
		u32 k = 0;
		while (k < build_flags_asked.n && build_flags_asked.v[k] != f) k++;
		if (k == build_flags_asked.n) fprintf(stderr, "pomar: warning: --flag %s, and no build::flag(\"%s\") asks for it\n", build_flags[i], build_flags[i]);
	}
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
		if (timing) fprintf(stderr, "pomar: total %.1f ms (%u lines, %u modules)\n", now_ms() - t0, total_lines(), mods.n);
		return 0;
	}

	char exe[4096];
	const char *ext = wasm ? ".wasm" : !strcmp(target_os, "windows") ? ".exe" : "";
	if (out) snprintf(exe, sizeof exe, "%s", out);
	else if (is_testcmd) {
		const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
		const char *nm = project_name[0] ? project_name : base;
		int nl = project_name[0] ? (int)strlen(nm) : (int)strlen(nm) - 4;   /* a file's name without .pmr */
		snprintf(exe, sizeof exe, "%s/pomar-test-%d-%.*s%s", tmp_dir(), (int)getpid(), nl, nm, ext);
	}
	else if (project_name[0]) {
		if (is_run) snprintf(exe, sizeof exe, "%s/pomar-run-%d-%s%s", tmp_dir(), (int)getpid(), project_name, ext);
		else snprintf(exe, sizeof exe, "%s%s", project_name, ext);
	} else {
		const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
		const char *dot = strrchr(base, '.');
		if (is_run) snprintf(exe, sizeof exe, "%s/pomar-run-%d-%.*s%s", tmp_dir(), (int)getpid(), dot ? (int)(dot - base) : (int)strlen(base), base, ext);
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
	gen_unchecked = unchecked;
	gen_trace = trace >= 0 ? trace : !release;   /* panics print the call chain: on in debug, off in release */
	/* the runtime names the frames from DWARF, which MSVC's link keeps too, as .debug_i and so on */
	if (gen_trace && !wasm && !strcmp(target_os, "windows")) gen_dwarf = 1;
	gen_shadow = gen_trace && wasm;              /* wasm keeps a shadow stack; native walks the frame pointers at panic time */
	gen_trace_slots = 65536;                     /* the size of the runtime's frame array under wasm */
	phase_begin("codegen");
	if (gen_program(exe, via_c, wasm ? 1 : jobs, gen_out, sizeof gen_out)) return 1;
	/* the generated files, one per code generator thread */
	char *gfiles[16]; int ngf = 0;
	for (char *p = strtok(gen_out, " "); p && ngf < 16; p = strtok(NULL, " ")) gfiles[ngf++] = xstrdup(p);
	{ char threads[32]; snprintf(threads, sizeof threads, " (%d thread%s)", ngf, ngf == 1 ? "" : "s"); phase_end(threads); }

	Toolchain tc;
	if (cross && !cc_given) {  /* zig links with its own lld; its -O0 turns on UBSan, which cc does not */
		memset(&tc, 0, sizeof tc);
		snprintf(tc.cc, sizeof tc.cc, "zig cc -target %s -fno-sanitize=undefined", cross->zig);
	} else tc = toolchain(cc_name);
	/* Linux raises the stack limit at start for the trace's deep recursion; Windows sets it at link time */
	if (!strcmp(target_os, "windows") && gen_trace && !wasm) strncat(tc.ld, tc.msvc ? " /STACK:268435456" : " -Wl,--stack,268435456", sizeof tc.ld - strlen(tc.ld) - 1);
	/* the panic-time walk needs frame pointers, no tail calls, and a DWARF 4 line table (the C
	   compiler's, from tinygen's #line); inlining by -O2 still merges frames */
	char tflags[160] = "";
	if (gen_trace && !wasm && !tc.msvc) {
		snprintf(tflags, sizeof tflags, " -g -gdwarf-4 -fno-omit-frame-pointer -fno-optimize-sibling-calls");
		/* Apple clang at -O2 inlines every function into pmr_entry, and -dead_strip then drops
		   their symbols: no frame left to name. Inline only what is marked inline. */
		if (release && !strcmp(target_os, "macos")) strncat(tflags, " -fno-inline-functions", sizeof tflags - strlen(tflags) - 1);
	}
	char libs[8192] = "";
	if (collect_libraries(&tc, wasm, libs, sizeof libs)) return 1;
	char cobjs[8192] = "";
	if (build_c_sources(&tc, wasm, release, cobjs, sizeof cobjs)) return 1;
	char rt_obj[PATH_MAX]; snprintf(rt_obj, sizeof rt_obj, "%s/rt.o", exe_dir);
	if (cross && !release && cross_runtime(&tc, rt_obj, sizeof rt_obj)) return 1;
	/* the module's C objects link before the libraries they may need */
	{ char both[16384]; snprintf(both, sizeof both, "%s%s", cobjs, libs); if (!FITS(libs, sizeof libs, "%s", both)) { fprintf(stderr, "pomar: too many C objects and libraries to link\n"); return 1; } }

	char objs[16384] = "";
	int rc = 0;
	phase_begin(via_c ? "C compile and link" : "link");
	if (via_c && !wasm) {
		/* compile the C files in parallel, then link */
		Proc procs[16];
		for (int k = 0; k < ngf; k++) {
			char cmd[16384];
			if (tc.msvc) snprintf(cmd, sizeof cmd, "%s /nologo /c /w %s " Q "%s" Q " /Fo" Q "%s.o" Q, tc.cc, release ? "/O2" : "/Od /Z7", gfiles[k], gfiles[k]);
			else snprintf(cmd, sizeof cmd, "%s -c -w %s%s " Q "%s" Q " -o " Q "%s.o" Q, tc.cc, release ? "-O2" : "-O0 -g", tflags, gfiles[k], gfiles[k]);
			if (gen_trace) repeat_line_directives(gfiles[k]);
			procs[k] = spawn_shell(cmd);
			size_t l = strlen(objs);
			snprintf(objs + l, sizeof objs - l, " " Q "%s.o" Q, gfiles[k]);
		}
		for (int k = 0; k < ngf; k++) { Ended st; wait_proc(procs[k], &st); if (!ended_ok(&st)) rc = 1; }
	} else for (int k = 0; k < ngf; k++) { size_t l = strlen(objs); snprintf(objs + l, sizeof objs - l, " " Q "%s" Q, gfiles[k]); }
	char cmdline[32768];
	if (rc) snprintf(cmdline, sizeof cmdline, "(C compile of the generated files)");
	else if (wasm) {
		/* tinygen writes x86-64 C; the code only assumes 8-byte pointer slots, which wasm32 code reads as uintptr_t */
		snprintf(cmdline, sizeof cmdline,
			"clang --target=wasm32 -O2 -w -ffreestanding -nostdlibinc -D__x86_64__ -I%s/../rt/wasm/include -c %s -o %s.o && "
			"clang --target=wasm32 -nostdlib -Wl,--no-entry -Wl,--allow-undefined -Wl,--export=pmr_start -Wl,--max-memory=4294967296 "
			"-Wl,-z,stack-size=8388608 %s.o %s/rt_wasm.o%s -o %s",
			exe_dir, gfiles[0], gfiles[0], gfiles[0], exe_dir, cobjs, exe);
		rc = system(cmdline);
		char o[4200]; snprintf(o, sizeof o, "%s.o", gfiles[0]); remove(o);
	} else {
		/* release links the runtime compiled at -O2 with the program; otherwise the prebuilt one */
		/* drop the C sections nothing calls: most of BearSSL in a program with no TLS */
		const char *gc = tc.msvc ? "" : !strcmp(target_os, "macos") ? " -Wl,-dead_strip" : " -Wl,--gc-sections";
		/* the objects go after /link: cl would warn about each .o name, the linker takes any */
		if (tc.msvc && release) snprintf(cmdline, sizeof cmdline, "%s /nologo /O2 /w /DPMR_RELEASE%s %s/../rt/rt.c /Fo" Q "%s.rt.obj" Q " /Fe:%s /link%s%s%s", tc.cc, gen_trace ? " /DPMR_TRACE" : "", exe_dir, exe, exe, tc.ld, objs, libs);
		else if (tc.msvc) snprintf(cmdline, sizeof cmdline, "link /nologo%s /out:%s%s %s%s", tc.ld, exe, objs, rt_obj, libs);
		else if (release) snprintf(cmdline, sizeof cmdline, "%s%s%s -O2 -w -DPMR_RELEASE%s%s %s %s/../rt/rt.c -lm -lpthread%s -o %s", tc.cc, tc.ld, gc, gen_trace ? " -DPMR_TRACE" : "", tflags, objs, exe_dir, libs, exe);
		else snprintf(cmdline, sizeof cmdline, "%s%s%s %s %s -lm -lpthread%s -o %s", tc.cc, tc.ld, gc, objs, rt_obj, libs, exe);
		rc = system(cmdline);
	}
	/* macOS keeps the DWARF in the objects, removed below: dsymutil gathers it into <exe>.dSYM,
	   where the panic-time walk reads the lines */
	int dsym = 0;
#ifdef __APPLE__
	dsym = rc == 0 && gen_trace && !wasm && !cross && !strcmp(target_os, "macos");
	if (dsym) {
		char dcmd[PATH_MAX + 64];
		snprintf(dcmd, sizeof dcmd, "dsymutil '%s' 2> /dev/null", exe);
		if (system(dcmd) != 0) dsym = 0;   /* no dsymutil: the chain just has no lines */
	}
#endif
	phase_end("");
	if (timing) fprintf(stderr, "pomar: total %.1f ms (%u lines, %u modules%s)\n", now_ms() - t0, total_lines(), mods.n,
		release ? ", release" : via_c && !wasm ? ", via C" : "");
	if (rc != 0) { fprintf(stderr, "pomar: %s failed:\n  %s\n", via_c ? "the C compile or link" : "link", cmdline); return 1; }
	for (int k = 0; k < ngf; k++) {
		if (!emit_c) remove(gfiles[k]);
		if (via_c && !wasm) { char o[4200]; snprintf(o, sizeof o, "%s.o", gfiles[k]); remove(o); }
	}
	if (tc.msvc && release) { char o[4200]; snprintf(o, sizeof o, "%s.rt.obj", exe); remove(o); }
	if (web) {
		if (write_web(webdir, webname, preloads, npre)) return 1;
		if (is_run) printf("built %s/index.html; serve the folder and open it, e.g. python3 -m http.server -d %s\n", webdir, webdir);
		return 0;
	}
	if (is_testcmd) {
		int code = run_tests(exe, wasm, cross, test_ids, test_names, test_decls.n, run_filter, verbose, timeout_ms);
		if (!out) remove_exe(exe, dsym);
		return code;
	}
	if (is_run) {
		char **av = xcalloc(sizeof(char *) * (size_t)(argc + 2));
		int k = 0;
		av[k++] = exe;
		for (int i = run_args; i < argc; i++) av[k++] = argv[i];
		av[k] = NULL;
		fflush(stdout);
		Proc pid = spawn_program(av, wasm, cross, NULL);
		Ended status;
		int started = wait_proc(pid, &status);
		remove_exe(exe, dsym);
		if (!started) return 1;
#ifdef _WIN32
		return status.code;
#else
		return status.exited ? status.code : 128 + status.sig;
#endif
	}
	return 0;
}
