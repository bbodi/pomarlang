/* What every pass stands on: allocation, the string interner, the OS layer of os.h, file names and
 * folder listings, and diagnostics (error_at, note_at, fatal, and the collected Diag list of the library). */
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#endif
#ifdef _MSC_VER
#define isatty _isatty
#else
#include <unistd.h>
#endif

/* ---- memory: every allocation the compiler makes ---- */

/* The library can place every compiler allocation in a caller-owned span. The span
 * is a reclaiming heap: pc_reset keeps table capacities and the interner, while
 * individual source buffers, overlays, indexes and temporaries are recycled. It
 * must outlive the compiler library and must never be reset by its owner. */
typedef struct XBlock XBlock;
struct XBlock {
	size_t size, prev_size, requested;
	XBlock *next_free, *prev_free;
	int is_free;
};
#define X_ALIGN 16u
#define X_HEADER ((sizeof(XBlock) + X_ALIGN - 1) & ~(size_t)(X_ALIGN - 1))
static u8 *xbase, *xend;
static XBlock *xfree_bins[sizeof(size_t) * 8];
static size_t xused, xpeak;
static int xstarted;   /* set by the first allocation, before any thread starts; later ones only read it */
static unsigned xclass(size_t n) { unsigned k = 0; while (n >>= 1) k++; return k; }
static void xlink(XBlock *b) {
	unsigned k = xclass(b->size);
	b->is_free = 1; b->prev_free = NULL; b->next_free = xfree_bins[k];
	if (b->next_free) b->next_free->prev_free = b;
	xfree_bins[k] = b;
}
static void xunlink(XBlock *b) {
	if (b->prev_free) b->prev_free->next_free = b->next_free;
	else xfree_bins[xclass(b->size)] = b->next_free;
	if (b->next_free) b->next_free->prev_free = b->prev_free;
	b->is_free = 0;
}
static XBlock *xnext(XBlock *b) {
	u8 *p = (u8 *)b + b->size;
	return p < xend ? (XBlock *)p : NULL;
}
static void xsplit(XBlock *b, size_t size) {
	if (b->size - size < X_HEADER + X_ALIGN) return;
	size_t tail = b->size - size;
	b->size = size;
	XBlock *r = (XBlock *)((u8 *)b + size);
	r->size = tail; r->prev_size = size; r->requested = 0;
	XBlock *next = xnext(r);
	if (next && next->is_free) { xunlink(next); r->size += next->size; }
	next = xnext(r); if (next) next->prev_size = r->size;
	xlink(r);
}
int xset_memory(void *memory, size_t bytes) {
	uintptr_t p = (uintptr_t)memory;
	size_t pad = (X_ALIGN - (p & (X_ALIGN - 1))) & (X_ALIGN - 1);
	if (xstarted || !memory || bytes > UINTPTR_MAX - p || bytes <= pad + X_HEADER + X_ALIGN) return 0;
	xbase = (u8 *)memory + pad;
	bytes = (bytes - pad) & ~(size_t)(X_ALIGN - 1);
	xend = xbase + bytes;
	memset(xfree_bins, 0, sizeof xfree_bins);
	XBlock *b = (XBlock *)xbase;
	b->size = bytes; b->prev_size = 0; b->requested = 0;
	xlink(b); xused = xpeak = 0; xstarted = 1;
	return 1;
}
size_t xmemory_used(void) { return xused; }
size_t xmemory_peak(void) { return xpeak; }
jmp_buf *xoom_bail;
static void xoom(void) {
	if (xoom_bail) { jmp_buf *to = xoom_bail; xoom_bail = NULL; longjmp(*to, 1); }   /* the library: this load or check ends, the process lives */
	fputs(xbase ? "compiler memory is full\n" : "out of memory\n", stderr);
	exit(2);
}
void xfree(void *p) {
	if (!p) return;
	if (!xbase || (uintptr_t)p < (uintptr_t)xbase || (uintptr_t)p >= (uintptr_t)xend) { (free)(p); return; }
	XBlock *b = (XBlock *)((u8 *)p - X_HEADER);
	if (b->is_free) { fputs("compiler memory: double free\n", stderr); abort(); }
	xused -= b->requested; b->requested = 0;
	XBlock *next = xnext(b);
	if (next && next->is_free) { xunlink(next); b->size += next->size; }
	if (b->prev_size) {
		XBlock *prev = (XBlock *)((u8 *)b - b->prev_size);
		if (prev->is_free) { xunlink(prev); prev->size += b->size; b = prev; }
	}
	next = xnext(b); if (next) next->prev_size = b->size;
	xlink(b);
}
void *xrealloc(void *p, size_t n) {
	if (!xstarted) xstarted = 1;
	if (!xbase) {
		p = realloc(p, n ? n : 1);
		if (!p) xoom();
		return p;
	}
	if (!n) n = 1;
	if (n > SIZE_MAX - X_HEADER - X_ALIGN) xoom();
	size_t size = (n + X_HEADER + X_ALIGN - 1) & ~(size_t)(X_ALIGN - 1);
	XBlock *old = p ? (XBlock *)((u8 *)p - X_HEADER) : NULL;
	if (old) {
		if (size > old->size) {
			XBlock *next = xnext(old);
			if (next && next->is_free && next->size >= size - old->size) {
				xunlink(next); old->size += next->size;
				next = xnext(old); if (next) next->prev_size = old->size;
			}
		}
		if (size <= old->size) {
			xsplit(old, size); xused -= old->requested; old->requested = n;
			xused += n; if (xused > xpeak) xpeak = xused;
			return p;
		}
	}
	XBlock *b = NULL;
	for (unsigned k = xclass(size); k < sizeof(size_t) * 8 && !b; k++)
		for (XBlock *it = xfree_bins[k]; it; it = it->next_free)
			if (it->size >= size) { b = it; break; }
	if (!b) xoom();
	xunlink(b); xsplit(b, size); b->requested = n;
	void *r = (u8 *)b + X_HEADER;
	if (p) { memcpy(r, p, old->requested < n ? old->requested : n); xfree(p); }
	xused += n; if (xused > xpeak) xpeak = xused;
	return r;
}
void *xcalloc(size_t n) {
	if (!xbase) {   /* the C library's zeroed memory: a large table costs only the pages that are written */
		if (!xstarted) xstarted = 1;
		void *z = calloc(1, n ? n : 1);
		if (!z) xoom();
		return z;
	}
	void *p = xrealloc(NULL, n);
	memset(p, 0, n ? n : 1);
	return p;
}
/* room for `entries` keys with the table at most half full */
COLD void u32map_reserve(U32Map *m, u32 entries) {
	u32 ncap = m->cap ? m->cap : 64;
	while (ncap < entries * 2) ncap *= 2;
	if (ncap == m->cap) return;
	u32 *old = m->slots, ocap = m->cap;
	m->slots = xrealloc(NULL, (size_t)ncap * 2 * sizeof(u32));
	memset(m->slots, 0xff, (size_t)ncap * 2 * sizeof(u32));
	m->cap = ncap; m->n = 0;
	for (u32 i = 0; i < ocap; i++) if (old[2 * i] != NONE) u32map_put(m, old[2 * i], old[2 * i + 1]);
	free(old);
}
void u32map_put(U32Map *m, u32 key, u32 val) {
	if (UNLIKELY((m->n + 1) * 2 > m->cap)) u32map_reserve(m, m->n + 1);
	for (u32 h = u32map_hash(key); ; h++) {
		u32 *s = m->slots + 2 * (size_t)(h & (m->cap - 1));
		if (s[0] == NONE) { s[0] = key; s[1] = val; m->n++; return; }
		if (s[0] == key) { s[1] = val; return; }
	}
}
void u32map_clear(U32Map *m) {
	if (m->n) memset(m->slots, 0xff, (size_t)m->cap * 2 * sizeof(u32));
	m->n = 0;
}
/* File bytes without stdio's lazily allocated FILE and read buffers. */
char *xread_file(const char *path, u32 *len) {
#ifdef _WIN32
	int fd = _open(path, _O_RDONLY | _O_BINARY);
	struct _stat64 st;
	if (fd < 0) return NULL;
	if (_fstat64(fd, &st) || st.st_size < 0 || (u64)st.st_size >= UINT32_MAX || (st.st_mode & _S_IFDIR)) { _close(fd); return NULL; }
#else
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0) return NULL;
	if (fstat(fd, &st) || st.st_size < 0 || (u64)st.st_size >= UINT32_MAX || !S_ISREG(st.st_mode)) { close(fd); return NULL; }
#endif
	size_t n = (size_t)st.st_size, at = 0;
	char *b = xrealloc(NULL, n + 1);
	while (at < n) {
		size_t want = n - at;
		if (want > 0x40000000u) want = 0x40000000u;
#ifdef _WIN32
		int got = _read(fd, b + at, (unsigned)want);
#else
		ssize_t got = read(fd, b + at, want);
#endif
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) break;
		at += (size_t)got;
	}
#ifdef _WIN32
	_close(fd);
#else
	close(fd);
#endif
	if (at != n) { xfree(b); return NULL; }
	b[n] = 0; *len = (u32)n;
	return b;
}
char *xstrdup(const char *s) { size_t n = strlen(s); char *d = xrealloc(NULL, n + 1); memcpy(d, s, n + 1); return d; }
char *xfmt(const char *f, ...) {
	va_list ap; va_start(ap, f);
	va_list size_args; va_copy(size_args, ap);
	int n = vsnprintf(NULL, 0, f, size_args);
	va_end(size_args);
	if (n < 0) fatal("could not format text");
	char *s = xrealloc(NULL, (size_t)n + 1);
	vsnprintf(s, (size_t)n + 1, f, ap);
	va_end(ap);
	return s;
}

/* *len counts bytes stored. Even a clipped diagnostic can be appended to again. */
COLD void buf_addf(char *buf, size_t cap, size_t *len, const char *fmt, ...) {
	if (*len >= cap) return;
	size_t room = cap - *len;
	va_list ap; va_start(ap, fmt);
	int n = vsnprintf(buf + *len, room, fmt, ap);
	va_end(ap);
	if (n < 0) { buf[*len] = 0; return; }
	*len += (size_t)n < room ? (size_t)n : room - 1;
}

/* ---- interner: open addressing; the bytes live in blocks that never move, and the
   id -> pointer table is chunked so it never moves either. One thread interns; the code
   generator's workers only read it (intern_find) ---- */
#include "os.h"
const char **sptr_chunks[SCHUNKS];
u32 *slen_chunks[SCHUNKS];
static u32 nstr;
static char *blk; static size_t blk_left;
static u32 *stab, *shash; static u32 stab_cap;   /* open addressing: the id, and its full hash to skip the compare */

/* ---- os.h: the mutex, threads and directory listing ---- */
#ifdef _MSC_VER
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
void pmr_mutex_lock(pmr_mutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void pmr_mutex_unlock(pmr_mutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }
typedef struct { void *(*fn)(void *); void *arg; } ThreadStart;
static unsigned __stdcall thread_main(void *p) { ThreadStart s = *(ThreadStart *)p; free(p); s.fn(s.arg); return 0; }
int pmr_thread_start(pmr_thread *t, void *(*fn)(void *), void *arg) {
	ThreadStart *s = xcalloc(sizeof *s); s->fn = fn; s->arg = arg;
	errno = 0;
	uintptr_t h = _beginthreadex(NULL, 0, thread_main, s, 0, NULL);
	if (!h) { int err = errno ? errno : EAGAIN; free(s); return err; }
	*t = (pmr_thread)h;
	return 0;
}
int pmr_thread_join(pmr_thread t) {
	if (WaitForSingleObject((HANDLE)t, INFINITE) != WAIT_OBJECT_0) return -1;
	CloseHandle((HANDLE)t);
	return 0;
}
struct DIR { HANDLE h; WIN32_FIND_DATAA fd; int first; struct dirent ent; };
DIR *opendir(const char *path) {
	char pattern[4096]; snprintf(pattern, sizeof pattern, "%s/*", path);
	DIR *d = xcalloc(sizeof *d);
	d->h = FindFirstFileA(pattern, &d->fd);
	if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
	d->first = 1;
	return d;
}
struct dirent *readdir(DIR *d) {
	if (!d->first && !FindNextFileA(d->h, &d->fd)) return NULL;
	d->first = 0;
	snprintf(d->ent.d_name, sizeof d->ent.d_name, "%s", d->fd.cFileName);
	return &d->ent;
}
int closedir(DIR *d) { FindClose(d->h); free(d); return 0; }
#else
void pmr_mutex_lock(pmr_mutex *m) { pthread_mutex_lock(m); }
void pmr_mutex_unlock(pmr_mutex *m) { pthread_mutex_unlock(m); }
int pmr_thread_start(pmr_thread *t, void *(*fn)(void *), void *arg) { return pthread_create(t, NULL, fn, arg); }
int pmr_thread_join(pmr_thread t) { return pthread_join(t, NULL); }
#endif
#if defined(_WIN32) && !defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
int pmr_replace_file(const char *from, const char *to) {
#ifdef _WIN32
	return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
	return rename(from, to) == 0 ? 0 : -1;
#endif
}
int pmr_pid(void) {
#ifdef _MSC_VER
	return _getpid();
#else
	return (int)getpid();
#endif
}
int pmr_cpus(void) {
#ifdef _WIN32
	SYSTEM_INFO si; GetSystemInfo(&si);
	int n = (int)si.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
	int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#else
	int n = 1;
#endif
	return n > 0 ? n : 1;
}

u32 intern_hash(const char *s, u32 n) {
	u32 h = 2166136261u;
	for (u32 i = 0; i < n; i++) { h ^= (u8)s[i]; h *= 16777619u; }
	return h;
}
static void stab_grow(void) {
	u32 ncap = stab_cap ? stab_cap * 2 : 8192;
	u32 *nt = xrealloc(NULL, ncap * sizeof *nt), *nh = xrealloc(NULL, ncap * sizeof *nh);
	memset(nt, 0xff, ncap * sizeof *nt);
	for (u32 j = 0; j < stab_cap; j++) {   /* the full hashes are kept: no string is hashed again */
		if (stab[j] == NONE) continue;
		u32 fh = shash[j], h = fh & (ncap - 1);
		while (nt[h] != NONE) h = (h + 1) & (ncap - 1);
		nt[h] = stab[j]; nh[h] = fh;
	}
	free(stab); free(shash); stab = nt; shash = nh; stab_cap = ncap;
}
StrId intern(const char *s, u32 len) { return intern_hashed(s, len, intern_hash(s, len)); }
/* fh is intern_hash(s, len), found by a caller that read the bytes already (the lexer) */
StrId intern_hashed(const char *s, u32 len, u32 fh) {
	if ((nstr + 1) * 2 >= stab_cap) stab_grow();
	u32 h = fh & (stab_cap - 1);
	while (stab[h] != NONE) {
		if (shash[h] == fh) {
			u32 id = stab[h];
			if (str_len(id) == len && memcmp(str_of(id), s, len) == 0) return id;
		}
		h = (h + 1) & (stab_cap - 1);
	}
	if (blk_left < (size_t)len + 1) {
		size_t want = len + 1 > (1u << 20) ? (size_t)len + 1 : (1u << 20);
		blk = xrealloc(NULL, want); blk_left = want;
	}
	memcpy(blk, s, len);
	blk[len] = 0;
	u32 id = nstr;
	if (id / SCHUNK >= SCHUNKS) { fprintf(stderr, "too many names\n"); exit(2); }
	if (!sptr_chunks[id / SCHUNK]) {
		slen_chunks[id / SCHUNK] = xrealloc(NULL, SCHUNK * sizeof(u32));
		sptr_chunks[id / SCHUNK] = xrealloc(NULL, SCHUNK * sizeof(char *));
	}
	sptr_chunks[id / SCHUNK][id % SCHUNK] = blk;
	slen_chunks[id / SCHUNK][id % SCHUNK] = len;
	nstr++;
	blk += len + 1; blk_left -= len + 1;
	stab[h] = id; shash[h] = fh;
	return id;
}
StrId intern_c(const char *s) { return intern(s, (u32)strlen(s)); }
StrId intern_find(const char *s, u32 len, u32 fh) {
	if (!stab_cap) return NONE;
	for (u32 h = fh & (stab_cap - 1); stab[h] != NONE; h = (h + 1) & (stab_cap - 1))
		if (shash[h] == fh && str_len(stab[h]) == len && memcmp(str_of(stab[h]), s, len) == 0) return stab[h];
	return NONE;
}
u32 intern_count(void) { return nstr; }

/* ---- file names, and lists of them ---- */

int ends_with(const char *s, const char *suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }
int is_pmr_name(const char *name) { size_t n = strlen(name); return n > 4 && !strcmp(name + n - 4, ".pmr"); }
int is_test_name(const char *name) { size_t n = strlen(name); return n > 9 && !strcmp(name + n - 9, "_test.pmr"); }
int is_test_stem(const char *name, size_t len) { return len > 5 && !memcmp(name + len - 5, "_test", 5); }

void list_push(StrList *l, const char *s) {
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 16; l->v = xrealloc(l->v, l->cap * sizeof *l->v); }
	l->v[l->n++] = xstrdup(s);
}
int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
int dir_names(const char *dir, StrList *out) {
	DIR *d = opendir(dir);
	if (!d) return 0;
	for (struct dirent *e; (e = readdir(d));) if (e->d_name[0] != '.') list_push(out, e->d_name);
	closedir(d);
	if (out->n) qsort(out->v, out->n, sizeof *out->v, cmp_str);
	return 1;
}
int skip_walk_dir(const char *name) { return name[0] == '.' || name[0] == '_' || !strcmp(name, "testdata"); }

/* ---- diagnostics ---- */
int n_errors;
int n_repaired;
void (*error_hook)(void);
int errors_quiet;

static void line_starts(Module *m) {
	if (m->line_start) return;
	u32 cap = m->src_len / 32 + 64, n = 0;
	u32 *starts = xrealloc(NULL, cap * sizeof *starts);
	starts[n++] = 0;
	const char *src = m->src, *end = src + m->src_len;
	for (const char *p = src; (p = memchr(p, '\n', (size_t)(end - p))); p++) {
		if (n == cap) { cap *= 2; starts = xrealloc(starts, cap * sizeof *starts); }
		starts[n++] = (u32)(p - src) + 1;
	}
	m->line_start = starts; m->nlines = n;
}
void prepare_line_starts(void) { for (u32 i = 0; i < mods.n; i++) line_starts(&mods.v[i]); }
/* the line index tok_pos found last on this thread: only a guess, checked against the table it is used on */
static __thread u32 last_line;
/* the index of the line holding byte off of m */
static u32 line_of_off(const Module *m, u32 off) {
	const u32 *starts = m->line_start;
	u32 n = m->nlines, guess = last_line;
	if (guess < n && starts[guess] <= off) {   /* lookups mostly stay on a line or move down a little */
		if (guess + 1 == n || off < starts[guess + 1]) return guess;
		if (guess + 2 == n || off < starts[guess + 2]) return last_line = guess + 1;
	}
	u32 lo = 0, hi = n;
	while (hi - lo > 1) { u32 mid = (lo + hi) / 2; if (starts[mid] <= off) lo = mid; else hi = mid; }
	return last_line = lo;
}
void tok_pos(u32 tok, u32 *line, u32 *col) {
	Module *m = &mods.v[toks.v[tok].mod];
	u32 off = toks.v[tok].off;
	line_starts(m);
	u32 lo = line_of_off(m, off);
	*line = lo + 1; *col = off - m->line_start[lo] + 1;
}

u32 tok_len(u32 tok) {
	if (tok == NONE || tok >= toks.n) return 0;
	Tok t = toks.v[tok];
	if (t.kind == T_NL || t.kind == T_EOF) return 0;
	Module *m = &mods.v[t.mod];
	const char *s = m->src;
	u32 end = m->src_len, i = t.off;
	if (tok + 1 < toks.n && toks.v[tok + 1].mod == t.mod && toks.v[tok + 1].off > t.off) end = toks.v[tok + 1].off;
	if (t.kind == T_STR && i + 2 < end && s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"') {   /* """raw""" */
		for (i += 3; i + 2 < end && !(s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"'); i++) {}
		return (i + 3 <= end ? i + 3 : end) - t.off;
	}
	if (t.kind == T_STR || t.kind == T_CHAR) {   /* to the closing quote, past escapes */
		while (i < end && s[i] != '"' && s[i] != '\'') i++;
		char q = i < end ? s[i++] : 0;
		while (i < end && s[i] != q && s[i] != '\n') i += (s[i] == '\\' && i + 1 < end) ? 2 : 1;
		return (i < end && s[i] == q ? i + 1 : i) - t.off;
	}
	if (t.kind == T_STR_HEAD || t.kind == T_STR_MID || t.kind == T_STR_TAIL) {   /* from " or } to the next ${ or the closing " */
		for (i++; i < end && s[i] != '"' && s[i] != '\n'; i += (s[i] == '\\' && i + 1 < end) ? 2 : 1) if (s[i] == '$' && i + 1 < end && s[i + 1] == '{') return i - t.off;
		return (i < end && s[i] == '"' ? i + 1 : i) - t.off;
	}
	/* anything else ends at the next token, a comment or a space */
	while (i < end && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n' && !(s[i] == '/' && i + 1 < end && s[i + 1] == '/')) i++;
	return i > t.off ? i - t.off : 1;
}

VecDiag diags;
VecDiagFix diag_fixes;
int diag_collect;
jmp_buf *diag_bail;
static DiagFix staged_fixes[2];   /* the edits the next error_code_at takes */
static u32 n_staged;

void diag_fix_stage(u32 off, u32 len, const char *text) {
	if (n_staged == sizeof staged_fixes / sizeof *staged_fixes) return;
	DiagFix f = {NONE, off, len, xstrdup(text)};
	staged_fixes[n_staged++] = f;
}
static void staged_drop(void) {
	for (u32 i = 0; i < n_staged; i++) free(staged_fixes[i].text);
	n_staged = 0;
}
void diag_truncate(u32 n) {
	for (u32 i = n; i < diags.n; i++) free(diags.v[i].msg);
	if (diags.n > n) diags.n = n;
	u32 kept = 0;
	for (u32 i = 0; i < diag_fixes.n; i++) {
		if (diag_fixes.v[i].diag < n) diag_fixes.v[kept++] = diag_fixes.v[i];
		else free(diag_fixes.v[i].text);
	}
	diag_fixes.n = kept;
}
int n_warnings, n_errors_shown;
static char *held;             /* the errors printed since the phase began, waiting for diag_flush */
static size_t held_n, held_cap;
static int holding;            /* the diagnostic being printed goes to held: an error, or a note on one */
static int greyed;             /* ... is drawn in grey: a warning, or a note on one */
static int err_note_dropped;   /* the error just dropped takes its notes with it */
void diag_reset(void) {
	diag_truncate(0);
	staged_drop();
	err_peek_forget();
	n_errors = 0;
	n_repaired = 0;
	n_warnings = 0;
	n_errors_shown = 0;
	err_note_dropped = 0;
	holding = 0;
	greyed = 0;
	held_n = 0;
}
static COLD void diag_push(int kind, u32 tok, const char *fmt, va_list ap) {
	char buf[4096];
	vsnprintf(buf, sizeof buf, fmt, ap);
	Diag d = {(u8)kind, NONE, 0, 0, xstrdup(buf), DCODE_NONE, NONE};
	if (tok != NONE && tok < toks.n) { d.file = toks.v[tok].mod; d.off = toks.v[tok].off; d.len = tok_len(tok); }
	vpush(diags, d);
}
int phase_open;
void phase_break(void) { if (phase_open) { fputc('\n', stderr); phase_open = 0; } }

/* On a terminal: errors in red, warnings in grey, a phase's errors held back and printed after its
   warnings, and a count at the end. In a pipe the output stays plain and in order. */
static int tty_state = -1;
static int on_tty(void) { if (tty_state < 0) tty_state = isatty(2); return tty_state; }
#define RESET "\033[0m"
static void out_v(const char *fmt, va_list ap) {
	if (!holding) { vfprintf(stderr, fmt, ap); return; }
	va_list again; va_copy(again, ap);
	int len = vsnprintf(NULL, 0, fmt, again);
	va_end(again);
	if (len < 0) return;
	if (held_n + (size_t)len + 1 > held_cap) {
		held_cap = (held_n + (size_t)len + 1) * 2;
		held = realloc(held, held_cap);
		if (!held) { fprintf(stderr, "out of memory\n"); exit(2); }
	}
	vsnprintf(held + held_n, (size_t)len + 1, fmt, ap);
	held_n += (size_t)len;
}
static void out(const char *fmt, ...) { va_list ap; va_start(ap, fmt); out_v(fmt, ap); va_end(ap); }
void diag_flush(void) {
	if (!held_n) return;
	phase_break();
	fwrite(held, 1, held_n, stderr);
	held_n = 0;
}
void diag_summary(void) {
	if (!on_tty() || (!n_errors_shown && !n_warnings)) return;
	diag_flush();
	phase_break();
	char warnings[48] = "";
	if (n_warnings) snprintf(warnings, sizeof warnings, "%d warning%s", n_warnings, n_warnings == 1 ? "" : "s");
	if (n_errors_shown) fprintf(stderr, "\033[1;31m%d error%s" RESET "%s%s\n", n_errors_shown, n_errors_shown == 1 ? "" : "s", n_warnings ? ", " : "", warnings);
	else fprintf(stderr, "\033[33m%s" RESET "\n", warnings);
}
/* starts a diagnostic of kind error, warning or note: picks where it goes and prints its position */
static void report_pos(const char *kind, u32 file, u32 off) {
	phase_break();
	int tty = on_tty();
	const char *kind_colour = "", *place_colour = "";
	if (kind[0] != 'n') { holding = tty && kind[0] == 'e'; greyed = tty && kind[0] == 'w'; }
	if (tty) {
		static int flush_at_exit;
		if (holding && !flush_at_exit) { atexit(diag_flush); flush_at_exit = 1; }
		if (kind[0] == 'e') { kind_colour = "\033[1;31m"; place_colour = "\033[1m"; }
		else if (kind[0] == 'w') { kind_colour = "\033[33m"; place_colour = "\033[90m"; }
		else { kind_colour = "\033[36m"; place_colour = greyed ? "\033[90m" : ""; }
	}
	const char *end = tty ? RESET : "", *text = greyed ? "\033[90m" : "";
	if (file == NONE) { out("%s%s:%s %s", kind_colour, kind, end, text); return; }
	Module *m = &mods.v[file];
	line_starts(m);
	u32 lo = line_of_off(m, off);
	out("%s%s:%u:%u:%s %s%s:%s %s", place_colour, m->path, lo + 1, off - m->line_start[lo] + 1, end, kind_colour, kind, end, text);
}
static void report_end(void) { out(greyed ? RESET "\n" : "\n"); }
void diag_print(const Diag *d) {
	report_pos(d->kind == DIAG_NOTE ? "note" : d->kind == DIAG_WARNING ? "warning" : "error", d->file, d->off);
	out("%s", d->msg);
	report_end();
}
static void vreport(const char *kind, u32 tok, const char *fmt, va_list ap) {
	if (tok == NONE || tok >= toks.n) report_pos(kind, NONE, 0);
	else report_pos(kind, toks.v[tok].mod, toks.v[tok].off);
	out_v(fmt, ap);
	report_end();
	if (kind[0] == 'e') n_errors_shown++;
	else if (kind[0] == 'w') n_warnings++;
}
u32 err_site = NONE, err_moved_from = NONE;
/* an error inside a generic instance of std, made from user code: reported at the call that made the instance */
static u32 err_place(u32 tok) {
	err_moved_from = NONE;
	if (err_site == NONE || tok == NONE || tok >= toks.n || err_site >= toks.n) return tok;
	if (!mods.v[toks.v[tok].mod].is_std || mods.v[toks.v[err_site].mod].is_std) return tok;
	err_moved_from = tok;
	return err_site;
}
int err_peeking;
typedef struct { u32 tok; char *msg; } PeekedError;
static VEC(PeekedError) peeked_errors;
void err_peek_forget(void) {
	for (u32 i = 0; i < peeked_errors.n; i++) free(peeked_errors.v[i].msg);
	peeked_errors.n = 0;
}
/* has a peek already reported this? During a peek, remembers it for the real check to come. */
static COLD int err_peeked(u32 tok, const char *fmt, va_list ap) {
	if (!err_peeking && !peeked_errors.n) return 0;
	char buf[4096];
	vsnprintf(buf, sizeof buf, fmt, ap);
	for (u32 i = 0; i < peeked_errors.n; i++) if (peeked_errors.v[i].tok == tok && !strcmp(peeked_errors.v[i].msg, buf)) return 1;
	if (err_peeking) { PeekedError e = {tok, xstrdup(buf)}; vpush(peeked_errors, e); }
	return 0;
}
static void error_v(u32 tok, DiagCode code, StrId subject, const char *fmt, va_list ap) {
	tok = err_place(tok);
	if (err_moved_from != NONE) staged_drop();   /* the edits are in std's text, the error is at the user's call */
	err_note_dropped = 0;
	if (diag_collect || !errors_quiet) {
		va_list again; va_copy(again, ap); err_note_dropped = err_peeked(tok, fmt, again); va_end(again);
	}
	if (err_note_dropped) {   /* not shown, but it counts: callers compare n_errors to see that a check failed */
		staged_drop();
		if (++n_errors > MAX_ERRORS) {
			if (diag_bail) longjmp(*diag_bail, 1);
			if (!diag_collect) { diag_flush(); fprintf(stderr, "too many errors\n"); exit(1); }
		}
		return;
	}
	if (diag_collect) {
		va_list again; va_copy(again, ap); diag_push(DIAG_ERROR, tok, fmt, again); va_end(again);
		diags.v[diags.n - 1].code = (u16)code; diags.v[diags.n - 1].subject = subject;
		for (u32 i = 0; i < n_staged; i++) { staged_fixes[i].diag = diags.n - 1; vpush(diag_fixes, staged_fixes[i]); }
		n_staged = 0;
		if (error_hook) error_hook();
		/* a guard against a pass that keeps reporting the same thing: the library stops, it never exits */
		if (++n_errors > MAX_ERRORS && diag_bail) longjmp(*diag_bail, 1);
		return;
	}
	staged_drop();
	if (!errors_quiet) {
		va_list again; va_copy(again, ap); vreport("error", tok, fmt, again); va_end(again);
		if (error_hook) error_hook();
	}
	if (++n_errors > MAX_ERRORS) {
		if (diag_bail) longjmp(*diag_bail, 1);   /* a quiet probe inside the library's check: it stops too, it never exits */
		diag_flush(); fprintf(stderr, "too many errors\n"); exit(1);
	}
}
void error_at(u32 tok, const char *fmt, ...) { va_list ap; va_start(ap, fmt); error_v(tok, DCODE_NONE, NONE, fmt, ap); va_end(ap); }
/* an error an editor answers with a quick fix: code says which, subject the name it is about */
void error_code_at(u32 tok, DiagCode code, StrId subject, const char *fmt, ...) {
	va_list ap; va_start(ap, fmt); error_v(tok, code, subject, fmt, ap); va_end(ap);
}
/* a warning: printed, or collected for the library (diag_collect); never counted. Quiet checks drop it */
void warn_at(u32 tok, const char *fmt, ...) {
	if (errors_quiet) return;
	va_list ap; va_start(ap, fmt);
	if (diag_collect) diag_push(DIAG_WARNING, tok, fmt, ap); else vreport("warning", tok, fmt, ap);
	va_end(ap);
}
void note_at(u32 tok, const char *fmt, ...) {
	if (err_note_dropped) return;
	va_list ap; va_start(ap, fmt);
	if (diag_collect) diag_push(DIAG_NOTE, tok, fmt, ap); else vreport("note", tok, fmt, ap);
	va_end(ap);
}
void fatal(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	diag_flush();
	fprintf(stderr, "pomar: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
	va_end(ap); exit(1);
}

/* ---- --time-trace: where the time goes, as nested zones ----
   A zone is a name, a detail (which function, which file) and the time from its begin to its end.
   Each thread keeps a list of its own, so the code generator's workers take no lock. The lists
   are written as a Chrome trace, which Perfetto (ui.perfetto.dev) and speedscope open.
   make tracy builds a compiler that sends the same zones to the Tracy profiler as well. */
#ifdef POMAR_TRACY
#include "tracy/TracyC.h"
#endif
int zones_on;
typedef struct { const char *name, *detail; u64 start, len; } Zone;
#define ZONE_DEPTH 64
typedef struct {
	Zone *v; u32 n, cap; u32 open[ZONE_DEPTH]; u32 depth;
#ifdef POMAR_TRACY
	TracyCZoneCtx tracy[ZONE_DEPTH];
#endif
} ZoneList;
#define ZONE_THREADS 32
static ZoneList zone_lists[ZONE_THREADS];   /* the main thread's is the first */
static u32 n_zone_lists;
static pmr_mutex zone_lock = PMR_MUTEX_INIT;
static __thread ZoneList *my_zones;
static const char *zones_path;
static u64 zones_t0;
static struct { const char *key; u64 value; } zone_counts[16];
static u32 n_zone_counts;

/* nanoseconds on a clock that only goes forward */
static u64 zone_now(void) {
#ifdef _MSC_VER
	LARGE_INTEGER freq, ticks; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&ticks);
	return (u64)((double)ticks.QuadPart * 1e9 / (double)freq.QuadPart);
#else
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
#endif
}
void zone_begin(const char *name, const char *detail) {
	ZoneList *l = my_zones;
	if (!l) {
		pmr_mutex_lock(&zone_lock);
		if (n_zone_lists < ZONE_THREADS) l = my_zones = &zone_lists[n_zone_lists++];
		pmr_mutex_unlock(&zone_lock);
		if (!l) return;   /* more threads than lists: this one is not recorded */
	}
	if (l->depth++ >= ZONE_DEPTH) return;   /* nested too deep to record; zone_end still counts it */
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 4096; l->v = realloc(l->v, l->cap * sizeof *l->v); if (!l->v) fatal("out of memory"); }
	l->open[l->depth - 1] = l->n;
	Zone *z = &l->v[l->n++];
	z->name = name; z->detail = detail; z->len = 0;
#ifdef POMAR_TRACY
	size_t name_len = strlen(name);
	TracyCZoneCtx tracy_zone = ___tracy_emit_zone_begin_alloc(___tracy_alloc_srcloc_name(0, "pomar", 5, name, name_len, name, name_len, 0), 1);
	if (detail) ___tracy_emit_zone_text(tracy_zone, detail, strlen(detail));
	l->tracy[l->depth - 1] = tracy_zone;
#endif
	z->start = zone_now();
}
void zone_end(void) {
	u64 now = zone_now();
	ZoneList *l = my_zones;
	if (!l || !l->depth) return;
	if (--l->depth >= ZONE_DEPTH) return;
	Zone *z = &l->v[l->open[l->depth]];
	z->len = now - z->start;
#ifdef POMAR_TRACY
	___tracy_emit_zone_end(l->tracy[l->depth]);
#endif
}
void zone_count(const char *key, u64 value) {
	if (!zones_on || n_zone_counts == 16) return;
	zone_counts[n_zone_counts].key = key; zone_counts[n_zone_counts++].value = value;
}
static void zone_json_str(FILE *f, const char *s) {
	fputc('"', f);
	for (; *s; s++) {
		u8 c = (u8)*s;
		if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
		else if (c < 0x20) fprintf(f, "\\u%04x", c);
		else fputc(c, f);
	}
	fputc('"', f);
}
void zones_finish(void) {
	if (!zones_on) return;
	u64 now = zone_now();
	zones_on = 0;
#ifdef POMAR_TRACY
	/* Tracy lets the process end only once every zone is closed: the ones still open here are this thread's */
	if (my_zones) for (u32 d = my_zones->depth < ZONE_DEPTH ? my_zones->depth : ZONE_DEPTH; d > 0; d--) ___tracy_emit_zone_end(my_zones->tracy[d - 1]);
#endif
	if (!zones_path) return;   /* the Tracy build without --time-trace: Tracy has the zones */
	FILE *f = fopen(zones_path, "wb");
	if (!f) { fprintf(stderr, "pomar: cannot write %s\n", zones_path); return; }
	fputs("{\"traceEvents\":[\n", f);
	fputs("{\"ph\":\"M\",\"pid\":1,\"tid\":0,\"name\":\"process_name\",\"args\":{\"name\":\"pomar\"}}", f);
	if (n_zone_counts) {
		fputs(",\n{\"ph\":\"M\",\"pid\":1,\"tid\":0,\"name\":\"pomar_counts\",\"args\":{", f);
		for (u32 i = 0; i < n_zone_counts; i++) fprintf(f, "%s\"%s\":%llu", i ? "," : "", zone_counts[i].key, (unsigned long long)zone_counts[i].value);
		fputs("}}", f);
	}
	for (u32 t = 0; t < n_zone_lists; t++) {
		ZoneList *l = &zone_lists[t];
		if (t) fprintf(f, ",\n{\"ph\":\"M\",\"pid\":1,\"tid\":%u,\"name\":\"thread_name\",\"args\":{\"name\":\"codegen worker %u\"}}", t, t);
		else fputs(",\n{\"ph\":\"M\",\"pid\":1,\"tid\":0,\"name\":\"thread_name\",\"args\":{\"name\":\"main\"}}", f);
		/* a zone still open ends now: an error left through it */
		for (u32 d = 0; d < l->depth && d < ZONE_DEPTH; d++) { Zone *z = &l->v[l->open[d]]; z->len = now - z->start; }
		for (u32 i = 0; i < l->n; i++) {
			Zone *z = &l->v[i];
			/* ts and dur are microseconds */
			fprintf(f, ",\n{\"ph\":\"X\",\"pid\":1,\"tid\":%u,\"ts\":%.3f,\"dur\":%.3f,\"name\":",
				t, (double)(z->start - zones_t0) / 1000.0, (double)z->len / 1000.0);
			zone_json_str(f, z->name);
			if (z->detail) { fputs(",\"args\":{\"detail\":", f); zone_json_str(f, z->detail); fputc('}', f); }
			fputc('}', f);
		}
	}
	fputs("\n]}\n", f);
	if (fclose(f)) fprintf(stderr, "pomar: cannot write %s\n", zones_path);
}
void zones_start(const char *path) {
	zones_path = path;
	zones_t0 = zone_now();
	zones_on = 1;
	atexit(zones_finish);   /* every exit writes the trace, an error's too; a failed codegen join _Exits with none */
}
